# CI Uses the Project Scripts

**Date:** 2026-12-02
**Status:** Implemented — ETIL v2.19.2 + etil-ci (see §6 for rollout)
**Follows:** `20261202A-build-dirs-in-project` (v2.19.1, build trees moved into the project)
**Repos touched:** `evolutionary-til` (this repo) and `etil-ci` (the private CI server)

---

## 1. Goal

The CI build on the deployment host should be **as close to a local build as
possible**. The way to get there is to make CI run the same entry points a
developer runs: `scripts/build-deps.sh`, `scripts/build.sh`, `scripts/test.sh`
and `scripts/deploy.sh`. CI keeps its job queue, logging and MCP surface; it
stops knowing how to configure, build or test ETIL.

## 2. Why now

v2.19.1 moved `build/` and `build-debug/` from the workspace into the project
(`ETIL_PROJECT_DIR`). Local builds, tests and the GitHub Actions run all passed.
The CI pipeline on the deployment host then failed at its **deploy** step:

```
=== Rebuilding release binary ===
ninja: fatal: chdir to '/workspace/src/build' - No such file or directory
```

CI builds with its own cmake/ninja/ctest commands into `/workspace/build*`, but
deploys with `scripts/deploy.sh`, which reads the build location from
`scripts/env.sh`. The two halves of one pipeline disagreed about where the
build lives. Production was not touched: the failure came before any Docker
build or container restart, so the running server stayed on v2.19.0.

This is the second instance of the same drift class. `etil-ci` commit
`e927e62` ("Add ETIL_BUILD_NATS_SINK=ON …") was a hand-sync of a CMake flag,
and `server/jobs.py` carries a standing warning:

> Must stay in sync with ETIL_CMAKE_COMMON_FLAGS in evolutionary-til/scripts/env.sh
> — the CI server's build path does NOT invoke build.sh … so env.sh changes do
> not flow through.

Patching the path (options A and B in the session that produced this doc)
would fix the symptom and keep the duplication. This design removes it.

## 3. How CI works today

| Piece | Behaviour |
|---|---|
| Trigger | `post-receive` hook on the bare repo → `tools/call pipeline` on the CI MCP server (`:9090`). `etci` drives the same server by hand. |
| Runner (`server/job_runner.py`) | Sequential queue. Each job: `git fetch` + `git reset --hard origin/master` in `/workspace/src` (persistent volume, never `git clean`), then runs its steps with `cwd=/workspace/src`, streaming to `/logs`. |
| Steps (`server/jobs.py`) | **Hand-rolled:** `cmake` configure with its own `CMAKE_FLAGS` copy, `ninja -C /workspace/build{,-debug}`, `ctest -j2 --repeat until-pass:3`. Deps from a read-only mount `/opt/etil-deps/v1`, configured *without* `FETCHCONTENT_FULLY_DISCONNECTED` because that prefix lacks nats.c. **Script-based:** `deploy.sh --local-deploy`, and the TUI build via `build-tui-deb.sh`. |
| Container | Ubuntu 24.04, toolchain matching local and GitHub, Docker CLI on the host socket, `network_mode: host`, `cpus: 2.0`, `mem_limit: 3g`. |

## 4. Design

### 4.1 Job → script mapping

| CI job | Steps after the change |
|---|---|
| `build <mode>` | `scripts/build-deps.sh <mode>` → `scripts/build.sh <mode>` → `scripts/test.sh <mode>` |
| `clean <mode>` | `scripts/build-deps.sh <mode>` → `scripts/build.sh <mode> --clean` → `scripts/test.sh <mode>` |
| `test <mode> [filter]` | `scripts/test.sh <mode> [--filter <regex>]` |
| `deploy [skip_build]` | `scripts/build-deps.sh release` → `scripts/build.sh release` → `scripts/test.sh release` → `scripts/deploy.sh --local-deploy` (`skip_build` omits the first three; `deploy.sh` still brings the release binary up to date, as today) |
| `pipeline` | `scripts/build-deps.sh all` → `scripts/build.sh all` → `scripts/test.sh all` → `scripts/deploy.sh --local-deploy` |
| `tui-build` | unchanged (already script-based) |

Every step is `["bash", "/workspace/src/scripts/<name>.sh", …]`. The scripts
derive all paths from their own location, so in CI:

- build trees land in `/workspace/src/build` and `/workspace/src/build-debug` —
  the same place, relative to the source, as on a developer machine;
- they survive between runs because the runner refreshes with
  `reset --hard` and never `git clean`;
- `deploy.sh` finds the release tree it expects, by construction.

`jobs.py` loses `CMAKE_FLAGS`, `_configure_cmd`, `_build_dir`, `_cmake_type`,
`_test_cmd` and the in-sync warning; what remains is the mapping table above.

### 4.2 Dependencies: CI builds its own, with the project recipe

`build.sh` adds `-DCMAKE_PREFIX_PATH=<deps> -DFETCHCONTENT_FULLY_DISCONNECTED=ON`
whenever `$ETIL_DEPS_PREFIX/<mode>` exists. The CI prefix `/opt/etil-deps/v1`
predates nats.c, so pointing `build.sh` at it would fail the NATS sink
configure.

**Decision:** CI builds its dependencies with `scripts/build-deps.sh` into its
own volume, `ETIL_DEPS_PREFIX=/workspace/deps`. This is the same superbuild
(`ci/deps/`) and the same manifest check (`ci/deps/manifest.json` vs the
installed copy) that produce a developer's `workspace/lib`. It is a no-op when
the manifest is unchanged, and rebuilds itself when `ci/deps` changes — which
today requires someone to rebuild `/opt/etil-deps/v1` by hand. The read-only
`/opt/etil-deps/v1` mount is retired once the first script-driven pipeline is
green.

Cost: the first pipeline builds every dependency on two CPUs. Later pipelines
pay only the manifest check.

### 4.3 Parallelism: `ETIL_JOBS`

Inside the container `nproc` reports the **host's** CPUs; `cpus: 2.0` is a CFS
quota and does not change it. Today:

- `build.sh` runs bare `ninja` → `nproc + 2` parallel C++ compiles;
- `test.sh` defaults to `ctest -j $(nproc)`;
- `ci/deps/build-deps.sh` hard-codes `ninja -j4`.

Under the 3 GB memory limit a debug build at host width risks the OOM killer.
CI avoids this today only because it bypasses the scripts (`-j2`).

**Change (this repo):** `scripts/env.sh` gains

```bash
ETIL_JOBS="${ETIL_JOBS:-$(nproc 2>/dev/null || echo 4)}"
```

and `build.sh` (`ninja -j "$ETIL_JOBS"`), `test.sh` (default `--parallel`) and
`ci/deps/build-deps.sh` use it. The deps script honours `ETIL_JOBS` only when it
is in the *environment* (`env.sh` does not export it): dependencies then build
one at a time (`ninja -j1`), each with `ETIL_JOBS` jobs
(`CMAKE_BUILD_PARALLEL_LEVEL`), so the peak is about `ETIL_JOBS` compiles. The
deployment host has 2 CPUs and about 3 GB of RAM shared with production, so a
superbuild at `ETIL_JOBS`² would be too much. Without it the script keeps its
historical `-j4`. Local behaviour is unchanged; CI sets
`ETIL_JOBS=2`.

### 4.4 Test retries are dropped

CI runs `ctest --repeat until-pass:3`; local runs and GitHub Actions do not.
A test that fails, then passes on a retry, is reported green in CI and red
everywhere else — the opposite of "as close to local as possible".

**Decision (2026-12-02):** drop the retries. CI runs `test.sh` exactly as a
developer does. A flaky test now fails the pipeline and gets fixed or
disabled in the source, where its status is visible to every runner. No
`ETIL_CTEST_REPEAT` knob is added; if one is ever needed it belongs in
`test.sh`, not in CI.

### 4.5 What stays CI-specific

Only the environment, set in `etil-ci/docker-compose.yml`:

| Variable | Value | Why |
|---|---|---|
| `ETIL_DEPS_PREFIX` | `/workspace/deps` | CI-owned dependency prefix (§4.2) |
| `ETIL_JOBS` | `2` | match the container's CPU quota and memory (§4.3) |

Everything else — CMake flags, build type handling, build-tree location,
test invocation, Docker image build, compose deploy — comes from this repo.

### 4.6 Checks already done

- `deploy.sh --local-deploy` needs no change: it already rebuilds release via
  `ninja -C "$ETIL_BUILD_RELEASE_DIR"` and stages the binary.
- The Docker build context is `ETIL_PROJECT_DIR`; `.dockerignore` already
  excludes `build/` and `build-debug/`, so in-project build trees are not sent
  to the daemon.
- `-DETIL_BUILD_TESTS=ON`, passed explicitly by CI today, is the CMake default.
- The CI image already has git, cmake, ninja and network access, which the
  dependency superbuild needs.

## 5. Changes

### 5.1 evolutionary-til (v2.19.2)

1. `scripts/env.sh`: `ETIL_JOBS` (§4.3).
2. `scripts/build.sh`: `ninja -j "$ETIL_JOBS"`.
3. `scripts/test.sh`: default `PARALLEL="$ETIL_JOBS"`.
4. `ci/deps/build-deps.sh`: honour `ETIL_JOBS` from the environment (§4.3).

### 5.2 etil-ci

1. `server/jobs.py`: rewrite to the mapping in §4.1; delete the hand-rolled
   cmake/ninja/ctest helpers and `CMAKE_FLAGS`.
2. `docker-compose.yml`: add `ETIL_DEPS_PREFIX` and `ETIL_JOBS`; drop the
   `/opt/etil-deps/v1` mount after the first green run.
3. Remove the stale `/workspace/build` and `/workspace/build-debug` from the
   `etil-ci-workspace` volume.
4. Rebuild and restart the CI container (`docker compose build && up -d`)
   while the queue is idle.

## 6. Rollout order

Pushing master to the CI remote **is** a deploy (the hook runs `pipeline`), so
the order matters:

1. ETIL v2.19.2 (§5.1): build + test locally, merge, push to **GitHub only**;
   wait for GitHub Actions to pass.
2. etil-ci (§5.2): commit, push to its remote, redeploy the CI container.
3. Push ETIL master + tags to the CI remote. This is the first script-driven
   pipeline: dependency build, full debug + release build, tests without
   retries, deploy. It deploys v2.19.2 (v2.19.1 was never deployed).
4. Verify with `etci status` / `etci log`: `=== SUCCESS ===` and the built-in
   smoke test (`initialize` → `interpret 42` → PASS); confirm the running
   container reports v2.19.2.
5. Drop the `/opt/etil-deps/v1` mount (§5.2 step 2) and redeploy CI.

If step 3 fails, production keeps the previous image; fix forward.

## 7. Risks

| Risk | Mitigation |
|---|---|
| First pipeline is long (deps + clean build on 2 CPUs) | One-off; run it when nothing else is queued. |
| Dropping retries exposes flaky tests | Intended (§4.4). Fix or disable in source. |
| Dependency superbuild needs network | CI already uses `network_mode: host` and fetched nats.c this way. |
| A script change now changes CI directly | Intended. Scripts are reviewed and tested locally before they reach the CI remote. |

## 8. Out of scope

GitHub Actions (`.github/workflows/ci.yml`) also calls cmake/ninja/ctest
directly and has the same drift exposure. With `ETIL_JOBS` in place it could
call the scripts too, keeping its ccache launcher flags; that is a separate
change.
