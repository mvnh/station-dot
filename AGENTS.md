# station-dot

Companion voice runtime for rooted Linux-based Yandex Stations (Quasar `aarch64` kernel,
typically 32-bit `armhf` userspace, constrained RAM/flash). Verified on Yandex Station Lite 2
(`Plum`, Linux 4.9.68 `aarch64`, firmware `0.6.1.29`); the core runtime is portable across
64-bit Linux Quasar stations, while the LED ring and hardware input adapter (`PlumAdapter`)
currently targets `Plum` and degrades gracefully on other models.

`station-dot` runs **alongside** stock Alice (`maind`), not as a full firmware replacement:
- **Alice** keeps household, smart-home, music/AirPlay, timer/alarm, and general Q&A tasks.
- **ChatGPT Dot** (bridged via a private Slack channel, e.g. `#dot-station`) handles personal
  context, agentic research, long-running tasks, and proactive notifications.
- **`station-dot`** is a compact C++20 daemon (static `aarch64-linux-musl` binary, target ≤ 10 MiB
  on disk, ≤ 15 MiB RSS) owning the Slack bridge, dialog state machine, persistent notification
  queue, native Uniproxy TTS / voice pipeline, hardware adapter, and the local 3-class ML
  Alice/Dot intent router.

## Stack

- **Runtime:** C++20, CMake + Ninja, RAII, no heavy runtime dependencies.
- **Host build & tests:** macOS `clang++` (`build-host/`), CTest (unit tests with fakes and
  loopback sockets; no heavy mocking framework).
- **Target cross-build:** static `aarch64-linux-musl` ELF via `zig c++` (`build-plum/`), running
  directly on the station's `aarch64` kernel without depending on stock 32-bit `glibc`.
- **Voice output:** native 48 kHz Yandex Uniproxy `TTS.Generate` (`ermil.gpu` for Dot,
  `shitova.gpu` for Alice handoffs/prompts) played via `aplay -D default` → ALSA `dmix`
  (coexists with Alice and AirPlay). Optional HTTP `SpeechClient` fallback remains configurable.
- **Voice input:** loopback `UniproxyProxy` intercepts Alice's ASR results and triggers native
  wake-wordless listening via `maind --cli` (`Start Conversation`) for follow-ups and alerts.

## Structure

- `README.md`: public setup guide, model compatibility, architecture, and Dot prompt template.
- `src/main.cpp`: config loading, dependency wiring, signal handling, graceful shutdown.
- `src/core/`: config, masked `Secret`, structured logger, clock/timer abstractions, atomic file I/O.
  Imports nothing from feature modules.
- `src/bridge/`: Slack Socket Mode (WSS + ACK + reconnect backoff/jitter), Web API
  (`apps.connections.open`, `auth.test`, `chat.postMessage`, `conversations.history`),
  `ResponseAssembler` (delta handling for `message_changed`, `[wait]` / interim status detection),
  `TextCleaner` (Slack `<url|label>` → `label`, Markdown stripping).
- `src/conversation/`: `DialogFSM` (`Idle`, `Listening`, `Transcribing`, `WaitingForDot`,
  `Speaking`, `FollowUpWindow`, `Error`), active `thread_ts` tracking, `awaiting_dot` state.
- `src/notification/`: persistent `Queue` under `/data/opt/station-dot/state/`, atomic writes,
  deduplication by `(channel, ts)` and `event_id`, `last_seen_ts` cursor recovery.
- `src/voice/`: `SpeechClient` interface + optional HTTP fallback implementation.
- `src/hardware/`: `IHardware` boundary interface; `PlumAdapter` (Linux-only: `Plum` LED ring
  `/sys/class/leds/plum:*` with `led_ring_fb` trigger handoff, `/dev/input/event1` `aw9610x`
  double-tap, `/dev/input/event0` `gpio-keys` mute switch, `aplay -D default`, `maind --cli`
  listening trigger); `FakeHardware` for host tests.
- `src/router/`: `IntentRouter`, local 3-class hashed ML classifier (`HashedMlClassifier`,
  16 384 buckets, 128 KiB `float32` weights, fail-open to Alice), optional `HttpRouteClassifier`,
  and loopback `UniproxyProxy`.
- `tools/router_train/`: zero-dependency Python 3 training pipeline (`train_router.py`,
  `requests.csv`, unit tests) exporting weights and Python↔C++ parity fixtures.
- `tests/`: host unit tests mirroring `src/` modules.
- `scripts/`: operational and packaging helpers (`package_station.sh`, `install.sh`,
  `uninstall.sh`, `service.sh`, `uniproxy_hook.sh`, `slack_probe.py`).
- `cmake/`: cross-compilation toolchain (`aarch64-linux-musl.cmake`).

## Commands

- `./scripts/verify.sh`: host configure (if needed), build, and run all CTest unit tests.
- `./scripts/verify.sh <ctest-regex>`: run matching unit tests only.
- `./scripts/verify.sh cross`: cross-compile static `aarch64-linux-musl` binary for the station.
- `bash scripts/package_station.sh`: build the release tarball `dist/station-dot-linux-arm64.tar.gz`.
- `python3 tools/router_train/train_router.py`: retrain the local 3-class ML intent router weights.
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
- Modify stock system files (`/system/vendor/quasar/*`, `/etc/asound.conf`, `/etc/init.d/*`)
  without an explicit spec and backup.
- Edit `AGENTS.md` without explicit user approval.

## Definition of done

- `./scripts/verify.sh` passes (host build + all CTest unit tests).
- `./scripts/verify.sh cross` passes whenever CMake, dependencies, or Linux/hardware code changed.
- `README.md` still matches the implemented behaviour.
