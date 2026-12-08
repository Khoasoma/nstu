# AGENTS.md — NSTU

Rules for any AI agent working in this repository (Antigravity, Codex CLI,
Claude Code, Gemini CLI). **Antigravity has no hooks**, so nothing here is
enforced mechanically — the only enforcement is `scripts/verify-gate.sh` plus
independent review. Read this before your first edit.

## What NSTU is

Windows classroom management and contest delivery over a LAN: a teacher app sees
and controls student PCs — screen monitoring, lock/unlock, chat, live view,
remote control, BYOD/lab contest delivery, exam network policy, and
reboot-to-restore (UWF).

| Executable | Role |
|---|---|
| `nstu-server.exe` | Teacher manager. Dear ImGui + D3D11 + UIA provider. Listens TCP **47001** and discovery UDP **47001**. |
| `nstu-service.exe` | Student LocalSystem service. Owns the authenticated link; enforces WFP policy; relays commands; launches the agent. |
| `nstu-agent.exe` | In-session student UI. JPEG capture, lock overlay, chat, `SendInput` with held-input fail-open guard. |
| `nstu-student.exe` | Student contest / BYOD IDE and exam workspace client (`client/student/`). |
| `nstu-diagnostics.exe` | Standalone readiness, diagnostics, and setup tool (`setup/`). |

Trust between server and client is anchored by a **six-digit pairing code (SAS)**.
Treat it as the security root: never auto-approve a pairing without the code
being confirmed on both machines.

## Hard rules

1. **Naming ban.** No C++ file, target, class or field may be named `moonlight`
   or `sunshine`. Vendor names belong only in UI strings, config, and docs.
2. **Commit identity** `khoasoma <songtu438@gmail.com>`. **Zero** attribution or
   `Co-Authored-By` lines.
3. **Never stage** `artifacts/`, `.claude/`, or `HANDOFF.md`.
4. **Never commit, push, or open/merge a PR** without an explicit human
   go-ahead. Leave finished work in the working tree and export backup patches
   under `artifacts/patches/`.
5. **Do not claim exam-safety.** While `common/src/wfp_allowlist.cpp` installs
   dual-stack IPv4/IPv6 (`ALE_AUTH_CONNECT_V4` / `ALE_AUTH_CONNECT_V6`)
   default-deny filters with explicit loopback, DHCP, DNS, server, and origin
   permits, DNS tunneling, local admin privilege boundaries, user-mode bypass
   vectors, and unverified physical/VM validation gates
   (`docs/PRODUCTION_VALIDATION.md`) remain open. Saying NSTU is exam-safe is
   false.
6. **Do not weaken the bar to reach green.** No deleted assertions, no skipped
   or disabled tests, no lowered thresholds, no stubbed implementations to make a
   test pass.
7. **Do not self-certify.** Report the actual gate output, not a claim.
8. **Protect the host OS.** Never execute privileged NSIS installers, service
   registrations (`nstu-service.exe`), live WFP filter installations, or UWF
   commands directly on the developer's host Windows OS. Run user-mode hermetic
   tests locally; reserve privileged runtime checks for disposable VMs or CI.

## The gate

Local — necessary but **not sufficient**:

```bash
export PATH=/d/Codex/tools/pwsh7:/c/msys64/ucrt64/bin:$PATH
# /d/Codex/tools/pwsh7 provides PowerShell 7 alongside Windows PowerShell 5.1
# /c/msys64/ucrt64/bin MUST precede /mingw64/bin, or tests die with 0xc0000139
./scripts/verify-gate.sh > build/gate.log 2>&1; echo $?          # fast gate
./scripts/verify-gate.sh --strict > build/gate.log 2>&1; echo $? # CI warning posture
```

The **real** gate is GitHub Actions on `windows-2022`: MSVC `/W4 /permissive-`
with `-DNSTU_ENABLE_WERROR=ON` (i.e. `/WX`), **Release**, across five jobs in
`.github/workflows/windows.yml` (`build-test`, `internal-vm-build`,
`dev-unprotected-build`, `webview2-host-build`, `release`), plus
`.github/workflows/production.yml` (`signed-release`, which requires all 9
validation gates in `docs/PRODUCTION_VALIDATION.md` to be `Passed`).

The default local build is **GCC, Debug, `WERROR=OFF`** — three independent
differences from CI. Commit `4e43e6a` was a signed/unsigned comparison that
MinGW did not flag and MSVC rejected. **Run `--strict` before you say done.**

### Gate caveats (read before trusting it)

- **Run it unpiped.** `./scripts/verify-gate.sh | tail` returns *tail's* exit
  status, so a FAIL becomes a silent 0. Redirect instead:
  `./scripts/verify-gate.sh --strict > build/gate.log 2>&1; echo $?`.
- **Use Git Bash** (`C:\Program Files\Git\bin\bash.exe`). MSYS bash has no `git`
  on PATH and the gate refuses to run.
- **Dual PowerShell runtime requirement.** `scripts/tests/required-regressions.mjs`
  intentionally tests packaging scripts under both `pwsh.exe` (7.x) and
  `powershell.exe` (5.1). Keep `/d/Codex/tools/pwsh7` on `PATH`.
- **Interactive desktop focus during UIA product tests.**
  `nstu.ui_accessibility_product` launches `nstu-server.exe` and queries
  `IUIAutomation::GetFocusedElement` and `SendInput` (both scoped by Windows to
  the active input desktop, e.g., `winsta0\Default`). Inside non-input sandbox
  desktops (such as Antigravity CLI's `exebox-*`, where `GetForegroundWindow()`
  is always `NULL`), `93/94` CTest suites pass while `#90` fails foreground
  acquisition by Win32 kernel design; never weaken or skip its assertions — run
  `./scripts/verify-gate.sh --strict` from an interactive Git Bash window on
  `Default` (or GitHub Actions `windows-2022`) to verify `94/94`.
- **MSVC is not installed on this machine** — only the VS Installer stub. CI is
  the sole MSVC check, so guard signed/unsigned conversions, narrowing casts,
  and unused variables carefully for `/W4 /WX`.
- **MSVC is authoritative, GCC is not a faithful mirror.** `--strict` uses GCC
  `-Werror`, which raises diagnostics MSVC does not, and vice versa. A green
  `--strict` does not prove CI will pass.
- **One suppression is deliberate:** `-Wno-free-nonheap-object`. GCC 15 raises it
  inside libstdc++'s `new_allocator.h` at `-O2`, inlined from an ordinary
  `std::vector` insert in `common/src/discovery.cpp` (pointer reported as
  `'<unknown>'`). That code performs no manual deallocation and MSVC `/WX` is
  clean on it — it is a false positive. **Do not restructure that code to
  silence it.**

## Multi-agent workflow & division of labour

- **Canonical workspace:** `D:\Codex\im\work\nstu-production` (keep builds and
  scratch outputs off low-free-space `C:\`).
- **Antigravity Coordinator plans, controls, and owns the gate.** It decomposes
  work into conflict-free slices under `artifacts/` (never staged), dispatches
  workers, verifies `./scripts/verify-gate.sh --strict` unpiped, and writes
  durable `.patch` receipts to `artifacts/patches/` after every green slice.
- **Codex CLI (`codex exec --approve-for-me`) implements and reviews.**
  - Run coding slices with explicit **disjoint file allowlists** so parallel
    workers never collide on shared files (especially `server/app/main.cpp` or
    `tests/CMakeLists.txt`).
  - Workers must not touch files outside their allowlist and must never run
    `git commit`, `git reset`, or `git checkout --`.
  - Run an independent review pass (`codex exec review` or a fresh non-author
    check) before declaring a slice complete.
- **Neon / read-only subagents** are optional lightweight research/audit helpers
  when quota is abundant; default to Codex CLI for token efficiency on long runs.
- **Report back:** files changed, names of tests added, patch receipt path, and
  verbatim build + ctest / gate output.

## Repository map

```
server/   teacher app + control plane        client/   service, agent, student, platform lib
common/   protocol, crypto, audit, WFP       setup/    installer + diagnostics
exam/     schema, studio (authoring), docs   tests/    ctest suite + script regressions
video/    DORMANT H.264 stack — zero production consumers; do not extend
```

## Environment traps

- Rebuilding the server requires stopping the running `nstu-server.exe` first —
  it locks the exe.
- Prefer a **graceful** server exit (tray → Exit) over force-kill; force-kill can
  lose the keyring and de-pair clients.
- A black Focus/remote surface on the test VM means a **disconnected RDP
  session**, not a bug — capture returns black when nothing composites.
- Test VM `192.168.1.237`; host `192.168.1.37`. Those credentials are test-only.


## Human full task-branch INDEV integration rule - October 29, 2026

The human explicitly authorized merging ALL committed current task-branch work
to main and marking it INDEV. This supersedes the completed-function-only rule
for this integration. Preserve existing tests/assertions, privacy/SAS and relevant
merged-tree CI/review checks. INDEV does not pass pending task/checkpoint, real
VM/peer/runtime or production acceptance, and does not authorize uploading private
original roadmaps or unrelated uncommitted work.
