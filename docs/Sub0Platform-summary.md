# Sub0Platform agent summary

Sub0Platform provides operating-system primitives across Windows, Linux, and WSL. The C++ library lives under `cpp/`, the Python package under `python/sub0platform/`, and shared behavior vectors under `conformance/`. HTTP requests and JSON codecs live in consumers or transport libraries. See the [repository guide](https://github.com/CraigHutchinson/Sub0Platform) and the [C++ build guide](https://github.com/CraigHutchinson/Sub0Platform/tree/main/cpp).

## Build and consume

- Use the C++23 target `Sub0Platform::sub0platform` and public headers `sub0platform/*.hpp`. Through CPM use `SOURCE_SUBDIR cpp` and a pinned revision. `SUB0PLATFORM_BUILD_TESTS` and `SUB0PLATFORM_INSTALL` control embedded test and install targets. {{source:cpp/CMakeLists.txt|add_library(Sub0Platform::sub0platform ALIAS sub0platform)}}
- Fallible APIs commonly use `std::expected<T, PlatformError>` with an operation, native code, and message. Some queries signal absence with an optional or return a boolean according to the header contract. {{source:cpp/include/sub0platform/error.hpp|struct PlatformError}}

## API map

- **Launch commands with explicit arguments.** Fill `ProcessSpec` with argv, cwd, and output policy, then use `Child` for a managed process or `runCaptured` for bounded collection. Set process-group/session and environment options deliberately. Inspect timeout and exit details along with output. {{source:cpp/include/sub0platform/process.hpp|std::expected<Captured, PlatformError> runCaptured(}}
- **Observe or stop processes.** `proc.hpp` holds PID, liveness, process lookup, and process-tree lifecycle helpers. Process ownership and cancellation policy belong to the caller. {{source:cpp/include/sub0platform/process.hpp|class Child}}
- **Persist files and coordinate writers.** `file.hpp` provides file reads, atomic replacement through `writeFileAtomic`, and `FileLock`. Coordinate multi-file transactions and recovery in the consumer. {{source:cpp/include/sub0platform/file.hpp|std::expected<void, PlatformError> writeFileAtomic(}}
- **Inspect the host.** `host.hpp` exposes host and CPU information. `wait.hpp` combines wait sources so callers can coordinate processes, pipes, or other supported handles.
- **Open connections.** `net.hpp` exposes raw sockets such as `SocketStream` and `SocketListener`. `ipc.hpp` covers local control sockets. {{source:cpp/include/sub0platform/net.hpp|class SocketStream}}
- **Test behavior.** `cpp/tests/` covers the native implementations. The dependency-free helper lives at `sub0platform/testing/check.hpp`.

The Python package provides environment/path conversion, per-user directories, process helpers, atomic writes, and exclusive locks. Use the implementations and tests under `python/` when checking Python behavior.
