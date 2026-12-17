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
- `proto`: gRPC contract, served by the optional gRPC adapter in `src/api`
- `include/gr4cp/cli`, `src/cli`: REST API client CLI
- `test`: unit, HTTP, CLI, and smoke tests
- `docs/api.md`: table of every REST route and gRPC RPC
- `docs/design.md`: architecture notes

## Requirements

- CMake 3.25 or newer
- C++23 compiler
- GNU Radio 4 installation with CMake package files
- Boost headers
- nlohmann-json
- cpp-httplib
- GTest
- Zlib
- pkg-config

The production block catalog is GNU Radio 4-backed only. With the default `GR4CP_ENABLE_GR4_CATALOG=ON`, configuration requires a working `gnuradio4` package. Server startup loads the plugins once, before it accepts requests. It searches the directories of `GNURADIO4_PLUGIN_DIRECTORIES`, then the installation's plugin directory, `gr::installedPluginDirectory()`. Two build options below replace or extend the installation's directory. The server exits with one line when no directory exists, a directory cannot be read, a plugin fails to load, no block is registered, or catalog reflection fails. It does not serve placeholder catalog data. A plugin directory holds plugins and block libraries, and it may hold other shared libraries. Startup passes over a shared object that loads, has no plugin entry point and registers nothing, such as a core library. `GNURADIO4_PLUGIN_DIRECTORIES` may therefore name a library directory such as `<prefix>/lib`. Any other shared object there that fails to load stops startup: a plugin or block library the loader refuses, or a file the dynamic linker cannot open. The line names the directory, the file and the loader's reason.

## Build And Test

```bash
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
```

If GNU Radio 4 is installed in a non-standard prefix:

```bash
cmake -S . -B build -DGR4CP_GNURADIO4_PREFIX=/path/to/gr4/prefix
```

`GR4CP_GNURADIO4_PREFIX` can also be provided as an environment variable.

Useful build options:

- `GR4CP_ENABLE_GR4_CATALOG=ON`: require the GNU Radio 4-backed catalog provider, enabled by default
- `GR4CP_SUPPRESS_IMPORTED_WERROR=ON`: strip inherited `-Werror` from imported GNU Radio 4 targets when needed
- `GR4CP_EXTRA_PLUGIN_DIRECTORIES=<dir>[:<dir>...]`: plugin directories searched in addition to the installation's plugin directory
- `GR4CP_PLUGIN_DIRECTORIES=<dir>[:<dir>...]`: plugin directories that replace the installation's plugin directory
- `GR4CP_ENABLE_GRPC=ON`: build the gRPC API next to the REST API, off by default; needs gRPC C++, protobuf, `protoc` and `grpc_cpp_plugin` (`libgrpc++-dev protobuf-compiler-grpc` on Ubuntu)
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

The server listens on `0.0.0.0:8080` by default. Override the port with `GR4CP_PORT`:

```bash
GR4CP_PORT=8090 ./build/gr4cp_server
```

Launchers can request an available loopback port and receive the selected port
through a file. The server reserves the socket before loading the catalogs, so
the port cannot be taken while startup is in progress:

```bash
GR4CP_PORT=0 GR4CP_PORT_FILE=/tmp/gr4cp.port ./build/gr4cp_server
```

`GR4CP_PORT_FILE` is only used when `GR4CP_PORT=0`.

`./build/gr4cp_server --help` prints the environment variables the server reads
and its plugin directories in search order, and exits without starting. The
server takes no other argument.

Temporary health check:

```bash
curl http://127.0.0.1:8080/healthz
```

## API Routes

`docs/api.md` lists every REST route and gRPC RPC in one table, with requests, responses and error codes.

## gRPC API

A server built with `GR4CP_ENABLE_GRPC=ON` also serves the API over gRPC when `GR4CP_GRPC_PORT` is set:

```bash
GR4CP_GRPC_PORT=50051 ./build/gr4cp_server
```

The contract is `proto/gr4cp/v1/control_plane.proto`. Each RPC maps to one REST endpoint and calls the same application service, so both APIs see the same sessions. The gRPC API listens on the REST API's host, without transport security, and `GR4CP_GRPC_PORT=0` selects a free port that the server prints and writes to the file `GR4CP_GRPC_PORT_FILE` names. The file is written once the gRPC API is listening, and is only used when `GR4CP_GRPC_PORT=0`. The standard `grpc.health.v1.Health` service is served as well, for tools that probe it.

- `ServerService`: `GetHealth`, the form of `GET /healthz`, with the same `ok` and `server_instance_id`; `GetVersion`, the form of `GET /version`, with the same `version` and `server_instance_id`
- `SessionService`: `CreateSession`, `ListSessions`, `GetSession`, `DeleteSession`, `StartSession`, `StopSession`, `RestartSession`
- `BlockSettingsService`: `GetBlockSettings`, `UpdateBlockSettings`
- `CatalogService`: `ListBlocks`, `GetBlock`, `ListSchedulers`, `GetScheduler`

Errors map to `INVALID_ARGUMENT` (REST 400), `NOT_FOUND` (404), `FAILED_PRECONDITION` (409) and `INTERNAL` (500). A failed call also carries the REST error code, such as `runtime_error`, in the trailing metadata key `gr4cp-error-code`.

Every call honours the client's deadline and cancellation: the client gets `DEADLINE_EXCEEDED` or `CANCELLED` at once, and a call the server has not begun does no work. A call that is already running in the server completes there. After a deadline on a call that changes a session, read the session to learn its state.

The server keeps gRPC's default limit of 4 MiB for a request message. A `CreateSession` whose flowgraph is larger fails with `RESOURCE_EXHAUSTED`, without a `gr4cp-error-code`; send such a flowgraph through `POST /sessions`. A client applies its own limit to each response, also 4 MiB by default, and can raise it if `ListBlocks` outgrows it.

Settings are typed: a 64-bit integer reads as an integer, where the REST API returns a decimal string. A complex value is a map of `real` and `imag`, as in REST. A settings `Value` with no kind set is `INVALID_ARGUMENT`; explicit `null_value` is the null setting. A block parameter with no enum labels returns an empty `enum_labels` map, where REST omits the object. Stream data is not served over gRPC. A session lists its streams, and their data is read from the REST paths.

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
- `GET /blocks`
- `GET /blocks/{id}`
- `GET /schedulers`
- `GET /schedulers/{id}`

`GET /healthz` and `GET /version` are temporary bootstrap endpoints and are not part of the product API.
`GET /version` returns the build version from CMake's `PROJECT_VERSION` with the `server_instance_id`.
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

Each read of a running session checks its run. The last error a block reported becomes `last_error`. A graph that finished reads `stopped`, and a graph that failed reads `error` with the run's error. Starting, stopping, restarting or deleting a session whose run already ended succeeds. A stop cancels the run: it does not wait for the blocks to process the samples already in the graph. A stop of a run that failed answers with the session in `error` and the run's error. A stop that fails leaves the session in `error`, and a second stop answers the session as it stands. A start or a restart answers 409 with the error code `settings_refused` when GNU Radio 4 refuses a value or an undeclared parameter of the graph while it builds the graph, or refuses a block's setting as the graph starts. The answer names each such key as `<unique name>.<key>` with its reason, by the block's unique name. An entry that names no key, such as a block's check that refuses the graph's values as a whole, reads `<unique name>: <reason>`. No run is left, and the session reads `error`. Every other failed start or restart answers 500.

## Runtime Stream Descriptors

When a running session contains supported authored stream-export metadata, session responses may include a `streams` array. This is runtime-derived session metadata, not a separate stream-management API.

Supported authored transport values:

- `http_snapshot`
- `http_poll`
- `websocket`

Authored stream metadata is read from graph block parameters. The preferred shape is nested under `parameters.stream`; compatibility flattened fields such as `stream_id`, `transport`, and `payload_format` are also accepted. The block needs to declare only `transport` and `endpoint`, which the runtime's binding sets. The nested `stream` map, and the flat `stream_id` and `payload_format` of a block that gets a binding, move under the block's `meta_information` before the graph loads, and none of them becomes a block setting.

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
- invalid supported stream metadata fails start or restart explicitly.
- a stream route of a session whose graph is ending by itself returns a conflict error.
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

Request bodies must be JSON objects. Supported values are `null`, boolean, integer, floating point, string, array, and nested object values. An integer from 9223372036854775808 to 18446744073709551615 is refused with 400 naming the key. A larger integer, or one below the signed 64-bit range, is a floating-point value. The block converts each array element to its setting's element type. An object with exactly the two numbers `real` and `imag` is a complex value. A read returns a list setting as an array and a complex value in the same two-number form. A 64-bit integer, signed or unsigned, reads as its decimal string, such as `"18446744073709551615"`. A smaller integer reads as a number. A patch takes a 64-bit setting, or an element of a list of them, as its decimal string or as a number. A client sends an unsigned value above the signed 64-bit range as its decimal string. The block reads the string as a decimal integer, ignoring surrounding whitespace and a trailing `#` comment. A string it cannot read, or one outside the setting's range, is refused with 400 naming the key.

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
