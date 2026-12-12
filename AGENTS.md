# Dot Station

Companion voice runtime for a rooted Yandex Station Lite 2 (`Plum`: Amlogic A113X, 4× Cortex-A53,
Linux 4.9.68 `aarch64` kernel, 32-bit `armhf` userspace, 489 MiB RAM, ~74 MiB free in `/data`).

Dot Station runs **alongside** stock Alice (`maind --plum`), not as a full firmware replacement:
- **Alice** keeps household, smart-home, music/AirPlay, timer/alarm, and general Q&A tasks.
- **ChatGPT Dot** (bridged via private Slack channel `#dot-station`) handles personal context,
  agentic research, long-running tasks, and proactive notifications.
- **`dot-station`** is a compact C++20 daemon (static `aarch64-linux-musl` binary, target ≤ 10 MiB
  on disk, ≤ 15 MiB RSS) owning the Slack bridge, dialog state machine, persistent notification
  queue, voice pipeline, Plum hardware adapter, and (Phase 3) the Alice/Dot intent router.

## Stack

- **Runtime:** C++20, CMake + Ninja, RAII, no heavy runtime dependencies.
- **Host build & tests:** macOS `clang++` (`build-host/`), CTest (unit tests with fakes and
  loopback sockets; no heavy mocking framework).
- **Target cross-build:** static `aarch64-linux-musl` ELF via `zig c++` (`build-plum/`), running
  directly on Plum's `aarch64` kernel without depending on Plum's 32-bit `glibc 2.30`.
- **Phase 1 Speech Server:** local Python HTTP server on MacBook (`speech_server/`) exposing
  `POST /v1/stt`, `POST /v1/tts`, `GET /health`. `dot-station` talks to it through an abstract
  `SpeechClient` so cloud providers (OpenAI / Yandex SpeechKit) plug in via config later.
- **Plum audio output:** `aplay -D default` → ALSA `soft_volume` → `dmix_spk` (coexists with
  Alice and AirPlay).
- **Plum microphone input:** VQE processed 16 kHz mono S16_LE stream (`maind` holds `hw:0,1`
  exclusively).

## Structure

- `docs/ARCHITECTURE.md`: phased architecture, verified Slack/Plum facts, and API contracts.
- `src/main.cpp`: config loading, dependency wiring, signal handling, graceful shutdown.
- `src/core/`: config, masked `Secret`, structured logger, clock/timer abstractions, atomic file I/O.
  Imports nothing from feature modules.
- `src/bridge/`: Slack Socket Mode (WSS + ACK + reconnect backoff/jitter), Web API
  (`apps.connections.open`, `auth.test`, `chat.postMessage`, `conversations.history`,
  `conversations.replies`), `ResponseAssembler` (delta handling for `message_changed`), `TextCleaner`
  (Slack `<url|label>` → `label`, Markdown stripping).
- `src/conversation/`: `DialogFSM` (`Idle`, `Listening`, `Transcribing`, `WaitingForDot`,
  `Speaking`, `FollowUpWindow`, `Error`), active `thread_ts` tracking for multi-message Dot replies.
- `src/notification/`: persistent `Queue` under `/data/opt/dot-station/state/`, deduplication by
  `(channel, ts)` and `event_id`, `last_seen_ts` cursor recovery.
- `src/voice/`: VAD, `SpeechClient` interface + HTTP implementation, audio playback queue.
- `src/hardware/`: `IHardware` boundary interface; `PlumAdapter` (Linux-only: `/dev/input/event1`
  `aw9610x` double-tap, `/dev/input/event0` `gpio-keys` mute switch, `/sys/class/leds/plum:*`,
  `aplay -D default`, VQE capture); `FakeHardware` for host tests.
- `src/router/`: (Phase 3) `IntentRouter` (deterministic rules + classifier, fail-open to Alice)
  and local Uniproxy proxy.
- `tests/`: host unit tests mirroring `src/` modules.
- `speech_server/`: local Mac STT/TTS HTTP server (Phase 1).
- `scripts/`: operational helpers (`slack_probe.py`, `deploy_tmp.sh`).
- `cmake/`: cross-compilation toolchain (`aarch64-linux-musl.cmake`).

## Commands

- `.agent-tasks/_verify.sh`: host configure (if needed), build, and run all CTest unit tests.
- `.agent-tasks/_verify.sh <ctest-regex>`: run matching unit tests only.
- `.agent-tasks/_verify.sh cross`: cross-compile static `aarch64-linux-musl` binary for Plum.
- `bash .github/workflows/conventional-title.sh "<title>"`: validate Conventional Commits header.

## Conventions

- **Layer boundaries:**
  - `core` imports nothing else in `src/`.
  - `bridge`, `conversation`, `notification`, `voice`, `router` depend only on `core` and abstract
    interfaces — never on Linux-specific headers (`<linux/input.h>`, sysfs paths) or `PlumAdapter`.
  - Hardware, network, clock, and filesystem boundaries sit behind small interfaces so every
    non-trivial state machine and parser is unit-tested on macOS with fakes.
- **Slack protocol invariants (verified on `#dot-station`):**
  - Strictly filter incoming events by `channel == config.channel_id` AND
    `bot_id == config.dot_bot_id`; ignore own bot messages to prevent echo loops.
  - Normal Dot replies arrive as complete `subtype == null` messages — dispatch to TTS with zero
    artificial debounce.
  - Multi-message replies share `thread_ts`; track `active_thread_ts` in `DialogFSM` and send
    follow-up turns with `thread_ts`.
  - On `subtype == "message_changed"`, compare updated text against already-spoken text by
    `inner_ts` and speak only the appended delta.
  - Convert Slack links `<url|label>` to `label` and drop bare `<url>` before TTS.
- **Security & privacy:**
  - Hold tokens (`SLACK_APP_TOKEN`, `SLACK_BOT_TOKEN`, API keys) in `core::Secret` whose
    formatting/logging always masks the value. Never log tokens or full auth headers.
  - Always verify TLS certificates against an explicit CA bundle; never disable certificate
    verification.
  - Respect the hardware mute switch (`/dev/input/event0`): when muted, disable microphone capture
    and auto-listening.
  - Phase 3 router must be **fail-open**: any proxy/classifier error or timeout (> 800 ms) passes
    the request untouched to stock Alice.
  - Never execute arbitrary text from Slack as a shell command.
- **Persistence & reliability:**
  - Write state files atomically (`write temp + fsync + rename`) to protect NAND/UBIFS on power
    loss. Minimize flash writes (keep verbose logs in RAM `/tmp` or stdout).
  - Pre-1.0 persisted state schemas may change incompatibly; corrupt/old state decodes as empty
    rather than crashing.
- **Tests:**
  - Guard code that fails silently or expensively: Slack event filtering & echo prevention,
    `message_changed` delta calculation, `TextCleaner` `<url|label>` parsing, `DialogFSM`
    transitions, `Queue` persistence & deduplication, `IntentRouter` rules & fail-open.
  - Use fakes, deterministic clocks, loopback sockets, and golden payloads from real Slack logs.
  - Break-check new guard tests once (`// MUTATION`) to prove the assertion fails.
- **Git:**
  - Branches: `feature|fix|refactor|test|docs|ci/<kebab-case>`.
  - Commit/PR titles: Conventional Commits `type(scope): subject`, ≤ 72 chars; allowed scopes live
    in `.github/workflows/conventional-title.sh`.

## Do not

- Commit `config.toml`, `credentials/`, `.env`, or any `xapp-` / `xoxb-` / API tokens.
- Disable TLS certificate verification or reuse leaked/device-hacked keys for new integrations.
- Pass untrusted Slack/STT text into `system()` / `popen()` / shell interpolation.
- Modify stock Plum system files (`/system/vendor/quasar/*`, `/etc/asound.conf`, `/etc/init.d/*`)
  without an explicit spec and backup.
- Edit `AGENTS.md`, `CLAUDE.md`, `CLAUDE.local.md`, `GEMINI.md`, or `.claude/`.

## Definition of done

- `.agent-tasks/_verify.sh` passes (host build + all CTest unit tests).
- `.agent-tasks/_verify.sh cross` passes whenever CMake, dependencies, or Linux/Plum code changed.
- `docs/ARCHITECTURE.md` and `README.md` (when present) still match the implemented behaviour.
