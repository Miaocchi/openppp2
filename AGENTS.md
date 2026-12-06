# AGENTS.md

Follow explicit user instructions and verify local toolchains before acting.

## Safety
- Inspect `git status` before editing and preserve unrelated or staged changes.
- Never launch `ppp`, alter routes/DNS/system proxy, install drivers, run privileged `ip netns`/elevated TUN tests, or interrupt active connections without explicit authorization.
- Never delete platform-specific (`windows/`, `linux/`, `darwin/`, `android/`, `ios/`, `Driver/`) or optional code merely because it is unbuilt on the current host.
- Never commit or print real node configs, keys, passwords, or tokens (`starrylink.net.*` at root are legacy tracked release/sample fixtures); run `git diff --cached --check` before committing.

## Checks
- Repo gates: `python tools/check_include_boundaries.py`, `python tools/check_repository_layout.py`, `python tools/check_vcxproj_sources.py`, `python tools/check_docs.py`, `python -m unittest discover -s tests/tooling -p "test_*.py"` (see `docs/development/TESTING.md`).
- C++ (`tests/cpp`): `bash scripts/run-cpp-tests.sh`; `bash scripts/run-cpp-asan-tests.sh`; `bash scripts/run-cpp-tsan-tests.sh`
- Go: `(cd go/guardian && go test ./...)`; `(cd go && go vet ./ppp/... && go test ./ppp/...)`
- Desktop & mobile: `(cd desktop/client && npm test && npm run build && cargo test --locked --manifest-path src-tauri/Cargo.toml)`; `(cd android && flutter test)`; `(cd ios/App && ./run-tests.sh)`
- Report exact commands run and any unverified platform or runtime behavior.
