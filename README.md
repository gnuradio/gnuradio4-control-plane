# gr4-control-plane

`gr4-control-plane` is a small C++23 REST service for creating and controlling GNU Radio 4 sessions.

It is designed as a focused control surface:

- create, list, inspect, start, stop, restart, and delete sessions
- update and read live block settings on running sessions
- expose a read-only GNU Radio 4-backed block catalog
- keep session state in memory
- keep HTTP and CLI layers thin over application services

The service is not a multi-tenant platform, graph editor, diagnostics system, plugin manager, or observability API. The core application boundary is `SessionService`; HTTP routes translate requests into service calls and serialize the result.

## Repository Layout

- `include/gr4cp/domain`, `src/domain`: session and catalog domain types
- `include/gr4cp/storage`, `src/storage`: in-memory session repository
- `include/gr4cp/runtime`, `src/runtime`: GNU Radio 4 runtime integration plus test stub runtime
- `include/gr4cp/app`, `src/app`: application services
- `include/gr4cp/api`, `src/api`: HTTP adapter
- `include/gr4cp/cli`, `src/cli`: REST API client CLI
- `test`: unit, HTTP, CLI, and smoke tests
- `docs/design.md`: architecture notes

## Requirements

- CMake 3.25 or newer
- C++23 compiler
- [GNU Radio 4 Core #291](https://github.com/gnuradio/gnuradio4-core/pull/291) with registered type declarations and the port schema
- [Blocks #255](https://github.com/gnuradio/gnuradio4-blocks/pull/255) and plugins rebuilt with the same Core SDK
- Boost headers (Asio, Beast)
- nlohmann-json
- cpp-httplib
- GTest

Every dependency is located with `find_package` in config mode, so each one must provide a CMake package config. This
repository does not fetch or build any of them. Some distribution packages of cpp-httplib ship only a pkg-config file and
no CMake package config, and are not enough on their own.

The [gr-deps superbuild](https://github.com/gnuradio/gnuradio4-deps) builds the third-party dependencies into a
single prefix with `-DTARGET_GR_CONTROL_PLANE=ON`. Emscripten builds need only nlohmann-json
(`-DTARGET_GR_CORE=OFF -DENABLE_NLOHMANN_JSON=ON`).

The production block catalog is GNU Radio 4-backed only. With the default `GR4CP_ENABLE_GR4_CATALOG=ON`, configuration requires a working `gnuradio4` package. Server startup loads the plugins once, before it accepts requests. It searches the directories of `GNURADIO4_PLUGIN_DIRECTORIES`, then the installation's plugin directory, `gr::installedPluginDirectory()`. Two build options below replace or extend the installation's directory. The server exits with one line when no directory exists, a directory cannot be read, a plugin fails to load, no block is registered, or catalog reflection fails. It does not serve placeholder catalog data. A plugin directory holds plugins and block libraries, and it may hold other shared libraries. Startup passes over a shared object that loads, has no plugin entry point and registers nothing, such as a core library. `GNURADIO4_PLUGIN_DIRECTORIES` may therefore name a library directory such as `<prefix>/lib`. Any other shared object there that fails to load stops startup: a plugin or block library the loader refuses, or a file the dynamic linker cannot open. The line names the directory, the file and the loader's reason.

## Build And Test

```bash
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
```

If GNU Radio 4 or the dependencies are installed in non-standard prefixes, list them in `CMAKE_PREFIX_PATH`:

```bash
cmake -S . -B build -DCMAKE_PREFIX_PATH="/path/to/gr4/prefix;/path/to/gr-deps/prefix"
```

Useful build options:

- `GR4CP_ENABLE_GR4_CATALOG=ON`: require the GNU Radio 4-backed catalog provider, enabled by default
- `GR4CP_EXTRA_PLUGIN_DIRECTORIES=<dir>[:<dir>...]`: plugin directories searched in addition to the installation's plugin directory
- `GR4CP_PLUGIN_DIRECTORIES=<dir>[:<dir>...]`: plugin directories that replace the installation's plugin directory
- `USE_CCACHE=ON`: use ccache when available, enabled by default

Built executables:

- `build/gr4cp_server`
- `build/gr4cp-cli`

Install the runtime with:

```bash
cmake --install build --prefix /path/to/prefix
```

The install includes `libgr4cp_core` and `libgr4cp_cli`. The installed server
and CLI use relative runtime paths to find those libraries under the same
prefix, so they do not depend on the build tree.

## Run The Server

```bash
./build/gr4cp_server
```

The server listens on `127.0.0.1:8080` by default. Only programs on the same machine reach it, through `127.0.0.1` or `localhost`. Override the port with `GR4CP_PORT`:

```bash
GR4CP_PORT=8090 ./build/gr4cp_server
```

`GR4CP_HOST` names another address to listen on: an IP address or `localhost`. The server does not authenticate its
clients, and a client can run any graph. `0.0.0.0` selects every IPv4 interface. `::` selects every IPv6 interface, and
on Linux every IPv4 interface too. Clients on other machines or in a container need such an address, and so does a
server that runs in a container:

```bash
GR4CP_HOST=0.0.0.0 ./build/gr4cp_server
```

Launchers can request an available loopback port and receive the selected port
through a file. The server reserves the socket before loading the catalogs, so
the port cannot be taken while startup is in progress:

```bash
GR4CP_PORT=0 GR4CP_PORT_FILE=/tmp/gr4cp.port ./build/gr4cp_server
```

`GR4CP_PORT_FILE` is only used when `GR4CP_PORT=0`, and `GR4CP_HOST` only with any other port.

On POSIX systems SIGTERM and SIGINT request an orderly shutdown. The listener
stops admitting connections, closes streams and interrupts incomplete requests
and blocked writes. HTTP handlers already running can finish and send replies
that fit in the socket buffer. The server joins the HTTP workers, then stops
the remaining runs before releasing their plugins. Clients that need final
block values must stop and inspect their sessions before terminating the server.

A successful shutdown exits with code 0. A failed stop or a session whose
last run failed produces an error message and exit code 1, even if a client
already read the failure. Starting a new run or deleting the session clears
the previous run's result.

Repeated signals leave the original 15-second grace period in force. If
teardown stalls, the server exits with code 124. The timeout message on
standard error is best effort. A blocked log writer can delay exit by at most
250 ms beyond the deadline. Cleanup may be incomplete. Docker's default Linux stop
timeout is 10 seconds. Use [`docker stop --timeout 20 CONTAINER`](https://docs.docker.com/reference/cli/docker/container/stop/)
to give the server time to finish before Docker sends SIGKILL.

`./build/gr4cp_server --help` prints the environment variables the server reads
and its plugin directories in search order, and exits without starting. The
server takes no other argument.

Temporary health check:

```bash
curl http://127.0.0.1:8080/healthz
```

## HTTP API

The public product API is limited to these endpoints:

- `POST /sessions`
- `GET /sessions`
- `GET /sessions/{id}`
- `DELETE /sessions/{id}`
- `POST /sessions/{id}/start`
- `POST /sessions/{id}/stop`
- `POST /sessions/{id}/restart`
- `POST /sessions/{id}/blocks/{unique_name}/settings`
- `GET /sessions/{id}/blocks/{unique_name}/settings`
- `GET /sessions/{id}/streams/{stream}/http`
- `GET /sessions/{id}/streams/{stream}/ws`
- `GET /blocks`
- `GET /blocks/{id}`
- `GET /schedulers`
- `GET /schedulers/{id}`

`GET /healthz` is a temporary bootstrap endpoint and is not part of the product API.
HTTP and WebAssembly health and session responses include `server_instance_id`, stable
for the server process or loaded WebAssembly module and regenerated on restart.
Clients must not reuse ownership across instances.
A new instance does not establish that external device tasks have stopped.

Errors are returned as JSON:

```json
{
  "error": {
    "code": "validation_error",
    "message": "request body must be valid JSON"
  }
}
```

The status and the code name the cause. Clients branch on these two. The message is for a person to read.

| Status | Code | Cause |
|---|---|---|
| 400 | `validation_error` | The request is malformed, or a settings update holds a value or a name the block refuses |
| 400 | `block_name_ambiguous` | More than one block of the session has the name; the message lists them |
| 404 | `session_not_found` | No session has the id |
| 404 | `block_not_found` | The catalog has no block type with the id, or no block of the session has the name |
| 404 | `scheduler_not_found` | No scheduler has the id |
| 404 | `stream_not_found` | The running session has no stream with the id on that route |
| 404 | `not_found` | WebAssembly module only: no route matches the method and the path |
| 409 | `invalid_state` | The state of the session does not allow the request |
| 409 | `settings_refused` | A start or restart stops on a setting of the graph |
| 409 | `graph_refused` | A start or restart cannot build the graph: the stream metadata is invalid, the document does not load, a block's constructor fails, two ports cannot be connected, or no scheduler has the `scheduler_id` |
| 500 | `runtime_error` | A start, stop, restart, removal, stream request or settings request fails for another reason |
| 500 | `catalog_error` | The block catalog cannot be read |
| 500 | `scheduler_catalog_error` | The scheduler catalog cannot be read |
| 500 | `internal_error` | Any other fault of the server |
| 502 | `bad_gateway` | The server got no answer from its internal route, for example within 45 s |

These answers have no JSON body:

| Status | Cause |
|---|---|
| 400 | A `multipart/form-data` body names no boundary |
| 404 | No route matches the method and the path |
| 405 | The method is not `GET`, `POST` or `DELETE` |
| 413 | A body over 8 KiB has the content type `application/x-www-form-urlencoded` |
| 416 | The `Range` header is malformed or outside the answer |
| 426 | A request to a WebSocket stream route asks for no upgrade |

The server decodes the percent escapes of a path once: `a%2Bb` and `a+b` both name `a+b`. A malformed escape in the path, such as `%zz`, answers 400 with `validation_error`.

The server closes the connection without an answer when the request body is over 1 MiB or the request line and headers are over 8 KiB.

An HTTP stream route forwards the answer of the block's own endpoint, with its status.

## Session Lifecycle

Create a session from inline GRC content:

```bash
curl -X POST http://127.0.0.1:8080/sessions \
  -H 'Content-Type: application/json' \
  -d '{"name":"demo","grc":"<inline grc content>"}'
```

`grc` is required and must be a non-empty string. `name` is optional and defaults to an empty string.

List sessions:

```bash
curl http://127.0.0.1:8080/sessions
```

Inspect a session:

```bash
curl http://127.0.0.1:8080/sessions/<id>
```

Start, stop, or restart a session:

```bash
curl -X POST http://127.0.0.1:8080/sessions/<id>/start
curl -X POST http://127.0.0.1:8080/sessions/<id>/stop
curl -X POST http://127.0.0.1:8080/sessions/<id>/restart
```

Delete a session:

```bash
curl -X DELETE http://127.0.0.1:8080/sessions/<id>
```

Session responses include `id`, `name`, `state`, `created_at`, `updated_at`, and `last_error`. Once a run has ended, they include `completion_reason`: `completed` for a graph that finished, `stopped` for a run a stop ended, and `error` for a run that failed or whose stop failed. A start or a restart clears it, and a failed start or restart leaves the session in `error` without it. A running session may also include runtime-derived stream descriptors when the submitted graph contains supported managed stream metadata.

Each successful session start or restart returns a new `execution_id`, retained with the run’s completion reason after it ends. Final block settings are copied without a byte cap after stop hooks finish, so settings remain readable while the runtime releases the blocks. A failed start or restart clears `execution_id`; it no longer names the previous run’s settings.

Each read of a running session checks its run. The last error a block reported becomes `last_error`. A graph that finished reads `stopped`, and a graph that failed reads `error` with the run's error. Starting, stopping, restarting or deleting a session whose run already ended succeeds. A stop cancels the run: it does not wait for the blocks to process the samples already in the graph. A stop of a run that failed answers with the session in `error` and the run's error. A stop that fails leaves the session in `error`, and a second stop answers the session as it stands. A start or a restart answers 409 with the error code `settings_refused` when GNU Radio 4 refuses a value or an undeclared parameter of the graph while it builds the graph, or refuses a block's setting as the graph starts. The answer names each such key as `<unique name>.<key>` with its reason, by the block's unique name. An entry that names no key, such as a block's check that refuses the graph's values as a whole, reads `<unique name>: <reason>`. A start or a restart answers 409 with the error code `graph_refused` when it cannot build the graph: the stream metadata is invalid, the document does not load, for example because no plugin has a block type it names, a block's constructor fails, two ports cannot be connected, or no scheduler has the `scheduler_id`. After each of these answers no run is left, and the session reads `error`. Every other failed start or restart answers 500.

## Runtime Stream Descriptors

When a running session contains supported authored stream-export metadata, session responses may include a `streams` array. This is runtime-derived session metadata, not a separate stream-management API.

Supported authored transport values:

- `http_snapshot`
- `http_poll`
- `websocket`

Authored stream metadata is read from graph block parameters. The preferred shape is nested under `parameters.stream`; compatibility flattened fields such as `stream_id`, `transport`, and `payload_format` are also accepted. The block needs to declare only `transport` and `endpoint`, which the runtime's binding sets. The nested `stream` map, and the flat `stream_id` and `payload_format` of a block that gets a binding, stay in the session plan and are removed from the runtime copy before the graph loads, and none of them becomes a block setting.

Each descriptor includes:

- `id`
- `block_instance_name`
- `transport`
- `payload_format`
- `path`
- `ready`

Behavior notes:

- `streams` appears only for running sessions.
- stored graph content is not rewritten when runtime bindings are derived.
- authored endpoint values may remain in graph content, but runtime-owned bindings define the active session descriptor when supported stream metadata is present.
- invalid supported stream metadata fails start or restart with 409 and the error code `graph_refused`.
- a stream route of a session whose graph is ending by itself returns a conflict error.
- a stream route with an unknown stream id, or with the route of the other transport, answers 404 with the error code `stream_not_found`.
- sessions without supported stream metadata omit `streams`.

## Live Block Settings

Settings updates operate only on running sessions. A settings read of a session whose run has ended, by itself or by a stop, answers with the settings the run left, until the session starts again or is deleted. A block is addressed by its name, its unique name or its `name` setting, in that order.

Apply a partial settings update:

```bash
curl -X POST http://127.0.0.1:8080/sessions/<id>/blocks/src0/settings \
  -H 'Content-Type: application/json' \
  -d '{"frequency":1250.0,"amplitude":0.5}'
```

Both modes stage the values on the block, which applies them at its next work call. A value the block refuses as the patch is checked, by its type, its limits or the block's own check, is answered at once with 400 naming the key. A success means the values were accepted, not yet applied: a value whose apply fails later leaves every setting of that apply as it was, with no later report, so a client that needs to know reads the settings back. `applied_via` names the mode, `staged_settings` by default and `settings` for `mode=immediate`:

```bash
curl -X POST 'http://127.0.0.1:8080/sessions/<id>/blocks/src0/settings?mode=immediate' \
  -H 'Content-Type: application/json' \
  -d '{"frequency":1250.0}'
```

Request bodies must be JSON objects. Supported values are `null`, boolean, integer, floating point, string, array, and nested object values. An integer from 9223372036854775808 to 18446744073709551615 is refused with 400 naming the key. A larger integer, or one below the signed 64-bit range, is a floating-point value. The block converts each array element to its setting's element type. An object with exactly the two numbers `real` and `imag` represents a complex value for a declared complex setting. Ordinary map settings retain these keys as map entries. A read returns a list setting as an array and a complex value in the same two-number form. A 64-bit integer, signed or unsigned, reads as its decimal string, such as `"18446744073709551615"`. A smaller integer reads as a number. A patch takes a 64-bit setting, or an element of a list of them, as its decimal string or as a number. A client sends an unsigned value above the signed 64-bit range as its decimal string. The block reads the string as a decimal integer, ignoring surrounding whitespace and a trailing `#` comment. A string it cannot read, or one outside the setting's range, is refused with 400 naming the key.

Successful updates return:

```json
{
  "session_id": "sess_0123456789abcdef",
  "block": "src0",
  "applied_via": "staged_settings",
  "accepted": true
}
```

Read effective runtime settings:

```bash
curl http://127.0.0.1:8080/sessions/<id>/blocks/src0/settings
```

Response:

```json
{
  "settings": {
    "frequency": 1250.0,
    "amplitude": 0.5
  }
}
```

An update of a stopped or errored session, or of a session whose graph is ending by itself, returns a conflict error. So does a read of a session that has not run, or whose run is stopping. The service does not fabricate settings from stored GRC content.

## Block Catalog

The block catalog is read-only metadata for client tooling such as future `gr4-studio` integration. It is populated from GNU Radio 4 plugin loading, registry enumeration, and reflection.

```bash
curl http://127.0.0.1:8080/blocks
curl http://127.0.0.1:8080/blocks/blocks.math.add_ff
```

Catalog responses describe block IDs, names, categories, summaries, ports, and parameters. The catalog is independent of running sessions and is not runtime graph inspection.

The HTTP catalog and both provider listing operations read registered declarations without
constructing blocks. Core can initialize a settings temporary once per type in the
catalog process. A null default means unavailable. When `runtime_default` is true,
the effective value depends on runtime information. The default stays null even
if observation sees a placeholder such as zero or an empty string.

HTTP and WASM use the same setting fields. Treat absent metadata as unspecified.
Use `declared_type` for precision and `type` for the general value shape. Preserve
decimal strings for 64-bit integers, arrays, maps and complex objects with
`real` and `imag`. False, zero and empty text are valid declared defaults.
Explicit instance observation adds `observed_value` separately. Read the session
settings for live values.

Respect `runtime_mutability` restrictions even when `update_policy` is absent.
A writable setting with no policy is normally live. Reserve `stopped` and
`topology` changes for graph authoring. Treat unknown policies conservatively.
Display `unit` and `limits` when present. Validate against `minimum`, `maximum`,
their `_excluded` flags, and the typed `one_of` subset of possible values.
Use `enum_choices` for enum names. Avoid inferring constraints from prose.
The runtime makes the final decision on every submitted change.

Port lists follow declaration order. A fixed array has a `fixed_extent` and uses
indexed endpoints such as `in#0`. A dynamic collection can name its
`size_parameter`. Its inclusive bounds are `min_port_count` and `max_port_count` when
declared. With `count_source` set to `setting`, `expected_port_count` predicts the count
from a declared default. An unowned collection has source `unknown` until observation
provides a `snapshot`. Missing counts are unknown and zero means empty.
Schema version 1 also carries `collection_kind`, `port_kind`, `is_optional` and
`is_synchronous`. Only an observation supplies `current_port_count`. Observing a block
adds counts by name and direction, retaining declared types, order and extents
even when a collection has no members. Ports without a declaration schema
use the observed instance instead.

Framework defaults describe values before the block constructor and settings
hooks run. For example, PackBits declares an input chunk size of 1 and computes
8 for its default packing width. Read the session settings for effective values.

Only the explicit C++ operation
`observeDefaultInstance(id)` constructs one block to inspect held settings and actual ports.
It can fail independently of listing. Linux and macOS use a forked worker with a ten-second
timeout. Windows and WASM contain exceptions in-process. Observation does not start a graph.

The catalog no longer emits `render_port_count`, `handle_name_template`, `ui_hint`
or `visible`. Categories follow the registered namespace. Clients own grouping and
display. The session reserves block names for routing.

Use plugin ABI 20 for the host and every plugin. Core #291 adds `describeBlock`
and the port schema. Pin the native and WebAssembly
Blocks SDKs to builds of the same Core revision and rebuild the server and all
plugins in clean prefixes before switching SDKs.

## CLI

`gr4cp-cli` is a thin client for the session lifecycle API. It talks to a running server and defaults to `http://127.0.0.1:8080`.

Supported commands:

```text
gr4cp-cli sessions create --file <path> [--name <name>] [--url <url>]
gr4cp-cli sessions list [--url <url>]
gr4cp-cli sessions get <id> [--url <url>]
gr4cp-cli sessions start <id> [--url <url>]
gr4cp-cli sessions stop <id> [--url <url>]
gr4cp-cli sessions restart <id> [--url <url>]
gr4cp-cli sessions delete <id> [--url <url>]
```

Examples:

```bash
./build/gr4cp-cli sessions create --file demo.grc --name demo
./build/gr4cp-cli sessions list
./build/gr4cp-cli sessions start sess_0123456789abcdef
./build/gr4cp-cli sessions delete sess_0123456789abcdef
```

## Architecture Notes

The mandatory layers are explicit:

- `domain`: core data types and validation helpers
- `storage`: repository interface and in-memory implementation
- `runtime`: session runtime manager boundary and GNU Radio 4 implementation
- `app`: service layer and lifecycle semantics
- `api`: HTTP adapter

The HTTP layer parses, delegates, serializes, and maps errors. The CLI is only a REST API client and does not duplicate lifecycle logic. The block catalog remains separate from session lifecycle and uses a provider/service boundary.

## License

This project is licensed under the MIT License. See [LICENSE](LICENSE) for the full text.
