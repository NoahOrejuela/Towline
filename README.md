# Towline 0.2.0

Towline is a read-only local Windows RPC endpoint inventory tool. Version 0.2.0 preserves the one-shot inventory workflow and adds opt-in continuous endpoint-registration reconciliation.

## Scope

Towline 0.2.0 observes **RPC endpoint registrations** through the documented Windows RPC endpoint-mapper APIs. It does not inspect RPC procedure arguments or payloads, intercept RPC calls, inject into processes, install a service, establish persistence, execute remote commands, or send data to a remote destination.

Continuous mode is a foreground polling loop. It stops on Ctrl+C / SIGTERM or after the configured number of successful snapshots. It does not install itself or configure automatic startup.

## Build

### Windows x64 (MinGW-w64)

```sh
x86_64-w64-mingw32-g++ -std=c++17 -O2 -Wall -Wextra -Wshadow -Wconversion -Werror -static -o towline.exe towline.cpp -lrpcrt4 -ladvapi32
```

### Windows x64 (MSVC)

```bat
cl /nologo /std:c++17 /EHsc /MT /O2 /W4 towline.cpp /Fe:towline.exe rpcrt4.lib advapi32.lib
```

### Native tests (Linux)

```sh
python3 run_tests.py
```

The tests compile the portable core with mocked Windows platform functions. They do not exercise real Windows RPC APIs. The runner automatically performs a second native compiler pass when `clang++` or `zig` is available. A Windows cross-build is performed only when `zig` or MinGW-w64 is available.

## Usage

One-shot inventory (existing behavior):

```sh
towline.exe --pretty --flat
```

Continuous endpoint reconciliation:

```sh
towline.exe --watch --interval 5000
```

Bounded run for validation:

```sh
towline.exe --watch --interval 1000 --cycles 5 --output towline-events.jsonl
```

`--cycles 0` means run until interrupted. `--interval` accepts 100 through 3,600,000 milliseconds. In watch mode, `--output` is opened in append mode and each event is one compact JSONL record. Watch mode always emits JSONL; `--pretty` does not change event framing. `--bare` is rejected in watch mode.

Existing filters work in both modes:

```sh
towline.exe --watch --proto ncalrpc,ncacn_np --uuid 12345678-1234-abcd-ef00-0123456789ab
```

## Event types

- `monitor_started`
- `endpoint_observed` (initial successful baseline)
- `baseline_completed`
- `endpoint_added`
- `endpoint_removed`
- `endpoint_modified` (before/after endpoint records)
- `snapshot_reconciled`
- `collection_error`
- `monitor_stopped`

Each event contains a schema version, event ID, timestamp, source, and event type. Endpoint records preserve the existing Towline inventory fields. Initial baseline records are emitted individually so a large inventory does not become one oversized event.

## Reconciliation semantics

A successful snapshot is compared with the last successful snapshot. If enumeration fails, Towline emits `collection_error` and retains the previous baseline. It does not infer removals from a failed collection. The next successful snapshot is compared with the last successful baseline.

The endpoint identity key is interface UUID/version, object UUID, protocol sequence, endpoint, and address. Changes to the remaining descriptive/binding fields for a matching identity produce `endpoint_modified`. A change to an identity-key field is represented as removal plus addition.

## Operational notes

- The VM-detection gate and its associated probing code were removed from 0.2.0; the tool no longer restricts execution to virtual machines.
- Collection is local and read-only; no elevation is requested by the monitoring loop.
- Output-file writes in watch mode append JSONL. Protect the destination file with normal filesystem ACLs and avoid having multiple Towline instances write to the same file concurrently.
- The current version does not include SIEM network transport, a local durable queue, Windows service hosting, or RPC activity telemetry. These should be separate, explicitly configured additions.
- A successful native test run is not a substitute for testing the Windows API layer on supported Windows versions.
