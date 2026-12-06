# Development
> Status: Active
> Type: Index
> Last verified: 2026-12-06
>
> **Purpose:** Start source-backed native development in this repository.
> **Audience:** Contributors and maintainers.
> **Parent index:** [Documentation](../README.md) · **Chinese:** [开发文档](README_CN.md)

## Start here

| Task | Page |
|---|---|
| Follow the executable from entry point to runtime | [Source Reading Guide](SOURCE_READING_GUIDE.md) |
| Run the appropriate test set | [Testing](TESTING.md) |
| Build or evaluate the opt-in coroutine backend | [corocc build guide](COROCC_BACKEND.md) · [Validation record](COROCC_VALIDATION.md) |
| Review the dated Boost audit | [Boost compatibility audit (Chinese)](BOOST_187_COMPATIBILITY.md) |
| Follow repository conventions | [Code style](../governance/CODE_STYLE.md) · [Documentation style](../governance/DOCUMENTATION_STYLE.md) |
| Build, preview, and publish the bilingual site | [Documentation site](DOCS_SITE.md) |
| Browse testing and acceptance reports | [Testing reports](../testing/README.md) · [Desktop GUI acceptance](../testing/DESKTOP_GUI.md) · [Multipath acceptance (Chinese)](../testing/MULTIPATH_ACCEPTANCE_CN.md) |
| Review policy runtime evidence | [Linux live report (Chinese)](../testing/DNS_ROUTING_POLICY_LINUX_LIVE_CN.md) |
| Review policy design and phase records | [Design index](../design/README.md) |

## Native `ppp` build boundary

The root CMake project builds the native `ppp` executable and the `openppp2_lib` static library. It requires a C++17-capable toolchain.

On Linux and macOS, root CMake expects `THIRD_PARTY_LIBRARY_DIR` to contain the Boost, OpenSSL, and jemalloc layout used by the project. With a prepared dependency directory named `third-party` in the checkout, the basic native shape is:

```bash
cmake -S . -B build/native \
  -DCMAKE_BUILD_TYPE=Release \
  -DTHIRD_PARTY_LIBRARY_DIR=third-party
cmake --build build/native
```

The root configuration writes non-Windows native output to `bin/ppp`. It does not download or build that third-party dependency tree for you; compare the Linux/macOS CI workflows before recreating it locally.

On Windows, root CMake requires an active vcpkg triplet and looks for Boost, OpenSSL, and jemalloc there. The checked-in helper has a source-backed local x64 path:

```bat
build_windows.bat Release x64
```

Its parser accepts `Debug` or `Release` together with `x86`, `x64`, `arm64`, or `all` target arguments (defaulting to `Release all`), plus an optional `xtcp` argument. XTCP is enabled by default for `x64` (requiring `third-party\xtcp` prepared), while `x86` and `arm64` remain native/lwIP-only. The helper writes output to `bin\Debug` or `bin\Release`.

Android and iOS have their own CMake projects that produce libraries rather than the root native `ppp` executable. Treat those as platform-specific surfaces, not as alternate invocations of the root target.

## Build and test entry points

- [Testing](TESTING.md) distinguishes the standalone C++ suite from the root `ENABLE_TESTS` build.
- `scripts/run-cpp-tests.sh` configures and runs the focused C++ suite under `tests/cpp`.
- `scripts/run-cpp-coverage.sh` and `scripts/coverage.sh` have different coverage scopes and prerequisites.
- `scripts/run-lifecycle-sanitizers.sh` runs the standalone lifecycle sanitizer targets.

## CI facts

The checked-in workflows cover native Linux, Windows, and macOS builds, plus separate Android and platform surfaces. The primary unit-test workflow (`.github/workflows/test.yml`) runs standalone C++ checks, ThreadSanitizer, lifecycle sanitizers, P2P v2 isolated ASan/UBSan, Guardian/Go checks, Desktop Client frontend and Rust checks (`desktop-rust` on Ubuntu and Windows via `npm ci`, `npm test`, `npm run build`, and `cargo test --locked`), Flutter tests, and iOS logic tests.

## Current versus dated material

The English/Chinese pages in this index are current paired documentation. [`BOOST_187_COMPATIBILITY.md`](BOOST_187_COMPATIBILITY.md) is intentionally Chinese-only and marked as a dated source audit requiring re-verification; it is not a stable support matrix. [`LOCAL_CHANGE_SCOPE_CN.md`](LOCAL_CHANGE_SCOPE_CN.md) is a historical 2026-10-07 v2.1.7 preparation log and not current workspace state.
