# YLT URMA RPC on a single Reliable Device rail

## Scope and interfaces

Previously Store called coro_rpc, whose URMA socket posted directly through
one local Jetty and polled a native JFC. The optional build now supports

```text
Store -> coro_rpc -> socket (one sequence per direction)
                     -> Mooncake header provider -> Device (one rail)
                        -> Reliability Core -> leased local Jetty 1..N
                        -> same imported remote Jetty 0 -> shared JFR
                     <- Device FIFO <- token settlement <- private JFC
                     -> receive sequence window -> RPC byte stream
```

The [reference design](https://github.com/ren-shi-qi/AllDocs/blob/main/designDoc/ub-reliability-ylt-spdk-adaptation.md)
starts with fixed ordered sends. Here the existing YLT reorder window allows
multiple local senders immediately. Each connection gets a separate Device.
This keeps the sticky ordered state local to that connection. No routing
between rails, transparent reconnection, RPC replay or SPDK change is included.

| Layer | Entry point | Contract |
| --- | --- | --- |
| Client and server | try_make_urma_rpc_config | Cached process environment, validate before creating queues |
| YLT socket | init, write/read_handshake, import peer | Keep context, pool, registration and peer segment. Advertise only slot 0. Native v2/v3 unchanged. Fixed v4 and pooled v5 require matching peers and 21-bit sequence capability |
| Provider | open, bind | Pin context and pool, borrow the existing registration on that context, import one remote target. Device owns JFC, JFR, physical Jettys and target |
| YLT | post_send, pump_sends | Queue descriptors without another payload copy. Retry only definite EAGAIN at the head. Advance sequence once when Device takes ownership. Bound waits by ORDER_TIMEOUT_MS |
| Device | submit, prepare, tryLease, claimPost, post | Explicit software_ordered_send_imm enables RM SEND_IMM only. Map send.src on the local registration, preserve immediate data and zero length. Keep SEND and fence, comp_order, place_order on anchor. No READ/WRITE destination mapping or replay |
| Core | submit, onCompletion, progress | PooledHost coordinates host callbacks, lane pool tracks eligibility and leases, attempt token identifies physical completion. Device returns healthy members and retires failed ones. No changes to Core |
| Executor | poll_completion, postJfrWr | One poller. Device restores each direction's FIFO and original cookie. YLT verifies send cookies and matches RX slots, refills before buffering gaps and delivers by sequence. A send CQE does not prove remote execution |
| Shutdown | close, beginStop, pollJfc, close | Settle callbacks once. Keep posted slices pinned until completion or a proven fence. Late completions only drain old resources. If executor stops or about one second elapses without proof, retain those DMA resources for the process lifetime and emit a warning |

An ambiguous post belongs to Device until settlement. A timeout, fatal post,
CQ error or unrecoverable sequence gap closes the stream. The caller must
reconnect and decide application-level recovery. No background refill or
native probe area is configured. Repeated unproven drains consume memory and
queue resources. Stop the experiment and investigate any such warning.
The adapter preallocates its queues. Device still uses its existing per-WR
tracking allocations and mutex. Measure their cost with the fixed-path group.

## Build and check

Use a host with UMDK headers, liburma, Store dependencies and SpDiag installed.
Keep the deployment's existing device, CPU, IO, accelerator and TENT options.

```sh
git clone --recurse-submodules -b feat/ylt-ub-link-reliability https://github.com/BGQ99/Mooncake.git
cd Mooncake
git submodule status --recursive
git -C extern/yalantinglibs rev-parse HEAD
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DUSE_UB=ON \
  -DUSE_TENT=OFF -DWITH_TE=ON -DWITH_STORE=ON -DYLT_ENABLE_URMA=ON \
  -DMOONCAKE_ENABLE_SPDIAG=ON -DBUILD_UNIT_TESTS=ON
cmake --build build -j 8
ctest --test-dir build -R ub_reliability --output-on-failure
ctest --test-dir build -V -R ub_reliability_ylt_test
```

With YLT_ENABLE_URMA=ON the Reliable Device provider builds by default,
including when USE_TENT=OFF. Pass -DMOONCAKE_YLT_UB_RELIABILITY=OFF to
build only native YLT URMA. Disabling YLT_ENABLE_URMA disables the YLT
provider and preserves the previous choice for the next URMA build.

Older build directories may still cache the previous OFF default. CMake
cannot distinguish that value from an explicit opt-out. To restore the
new default without clearing other settings, run
`cmake -S . -B build -U MOONCAKE_YLT_UB_RELIABILITY -DYLT_ENABLE_URMA=ON`.

Expected YLT revision is 4aa01b01a8b45774af5d37a9b53390539528084c.
Use normal gitlink checkout, never submodule update --remote.
For TENT regression add -DUSE_TENT=ON in a separate build. The fake test
drives socket state and Device, copies captured SGE bytes into RX in order
2,3,1, finishes sends in reverse and checks callback order and buffer counts.
It does not exercise a real NIC, driver or Store service.

## Deployment matrix

Roll both ends together in a separate test deployment. Restart between runs.
Keep MC_RPC_PROTOCOL unset or at the existing non-rdma value. Verify both
ends logged successful URMA activation and the intended order and pool flags.
Exclude TCP fallback from results.

| group | MC_YLT_URMA_ORDER_MODE | MC_YLT_URMA_RELIABILITY_ENABLE | MC_YLT_URMA_POOL_ENABLE |
| --- | --- | --- | --- |
| A native SEND | 0 | 0 | 0 |
| B native ordered | 2 | 0 | 0 |
| C fixed Device | 2 | 1 | 0 |
| D pooled Device | 2 | 1 | 1 |

Both runtime enable flags default to zero, including builds with the provider.
Apply these common environment entries to client and server, preserving
DEVICE, EID_INDEX, TP_TYPE, PRIORITY and existing CPU and polling settings.

```yaml
- {name: MC_YLT_URMA_ENABLE, value: "1"}
- {name: MC_YLT_URMA_EVENT_MODE, value: "0"}
- {name: MC_YLT_URMA_SHARED_JFC, value: "0"}
- {name: MC_YLT_URMA_ORDER_WINDOW, value: "64"}
- {name: MC_YLT_URMA_ORDER_TIMEOUT_MS, value: "1000"}
- {name: MC_YLT_URMA_SEND_JETTYS_PER_RAIL, value: "4"}
- {name: MC_YLT_URMA_POOL_STATS, value: "1"}
```

Member count defaults to four in addition to the anchor. The three diagnostic
flags below default off. Set them on both ends before starting the processes.
Use stderr from a single process and correlate by socket ID within that process.
The connected line is emitted after peer import and handshake, even when
statistics are disabled. It identifies Native URMA, Reliable Device Fixed or
Reliable Device Pooled. An idle connection can close with zero posts.

* MC_YLT_URMA_POOL_STATS=1 enables cumulative periodic snapshots on the socket
  executor (one second) and final snapshots. UB socket_stats counts successful
  native posts and logical reliable admissions, including unresolved acceptance.
  pending includes queued work. UB SEND_IMM counts provider success (physical_ok),
  pooled success (submitted), active successful posts (inflight), peak, pressure,
  leases, returned leases, retired members and post_errors. Unknown acceptance
  is a subset of errors. Socket final is taken at close entry and Device final
  after drain. Quarantine is explicitly labeled when drain is unproven.
* MC_UB_RM_PATH_STATS=1 enables independent ub_rm_path_stats interval rows for
  fixed and pooled reliable sends. Group by socket, rail, local_eid and remote_eid.
  Only settled successful sends contribute to send_imm_wrs and send_imm_bytes.
  These are local completions, not proof of RPC execution.
* MC_UB_RM_FAULT_DIAG=1 enables Device fault and retirement events. There is
  no YLT probe area or active probe exchange. ub_rm_probe with event=skipped
  reason=disabled is diagnostic evidence of a skipped probe.

For D, look for increasing reliable and submitted counts on the same socket.
Require at least two distinct jetty IDs with posts greater than zero and peak
above one to demonstrate concurrent pooled use. Sequential traffic can reuse
one member. Never sum cumulative samples. Compare native and reliable counts
with the connected line before interpreting zero values. No periodic line is
expected for connections shorter than one second. Repeat performance runs
with diagnostics disabled.

Use get_buffer, protocol=ub, data_size=8MB, duration=30, target_qps=100000,
num_clients=1, num_threads=1. Record Query, QueryRpcTotal, QueryRpcCall,
ClientSendFull, ClientResponseWait, P99/P99.9, QPS, CPU and errors.
8 MB describes data movement. It does not determine the RPC message size.
Also run a single persistent echo connection with a 64 KiB binary payload,
4096-byte buffers, SEND_BUFFER_CNT=8 and RECV_BUFFER_CNT=16 (MC_YLT_URMA_
prefix). Compare all bytes and unique request IDs. Repeat with 4 and 16
concurrent calls. Check pool use per connection, then inject gaps and
reordering with the fake test. Abort on duplicate callbacks, timeouts,
unexpected fallback or retained DMA resources. Roll back both ends to B or A.

Confirm with the reliability team that RM permits multiple local Jettys per
target on the chosen bare device, that JFR error returns every receive CQE,
and that flush markers plus empty SQ prove quiescence on the installed SDK.
Bonding requiring the native local-Jetty import extension is unsupported by
the provider. Test bare RM first. Confirm SPDK inline capsule ownership,
C boundary, CID lifetime and remote access revocation separately.
