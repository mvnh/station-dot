# Dot Station

Dot Station is a C++20 companion runtime for a rooted **Yandex Station Lite 2
(Plum)**. Run it alongside stock Alice: Alice keeps household commands, music,
timers, and smart-home control; Dot connects a private Slack channel to ChatGPT.

The `--run` runtime receives Dot replies through Slack Socket Mode, cleans Slack
formatting, and synthesizes speech through the active authenticated Uniproxy
session. Dot uses the configurable `[speech].tts_voice` (default `ermil.gpu`), with
native 48 kHz PCM wrapped as WAV for the Linux `PlumAdapter`, matching Plum's
speaker mixer without resampling. If Uniproxy rejects the voice with a `System.*`
error, Dot retries once with `shitova.gpu`. No external speech server is required.
An optional `[speech].server_url` enables HTTP TTS fallback.

The local hashed ML intent router classifies requests as `alice`, `dot_by_scope`,
or `dot_explicit`, with 16 384 hash buckets and 128 KiB of `float32` weights.
Train the weights with `python3 tools/router_train/train_router.py`. Router errors
and timeouts fail open to Alice.

Say «Позови Дота» without a task and Alice asks «Что передать Доту?» using
`shitova.gpu`, then opens wake-wordless listening. The next utterance goes to Dot
without reclassification. Say «отмена» to cancel, or let the 15-second task window
expire. The prompt does not post an empty message to Slack.

After each successful final Dot reply finishes playing and no more reply segments are
queued, `dot-station` automatically opens Plum's native wake-wordless listening
window via `maind --cli`: it times out after about 3 seconds of silence and stays
open while you speak. Auto-listening is skipped on TTS/playback errors or when
muted. Say «А подробнее?» without repeating «Алиса» or «Дот»; a 15-second follow-up
dialog window posts follow-up turns into the same Slack thread. Follow-ups play
only a soft chime instead of a spoken handoff. Household commands still go to
Alice, and closing phrases such as «спасибо» or «не надо» close the thread.
Alice's native listening ring stays available during the window.
Interim statuses tagged with `[wait]` (case-insensitive), short Russian hold-on
phrases such as «Секунду.», and continuation promises such as «сейчас перепроверю»
are spoken with `[wait]` stripped. The purple waiting LED stays on until the real
answer arrives, without opening follow-up listening early.

Phase 2 proactive Dot messages are saved in a persistent queue at
`state_dir/notifications.json`. On startup, `conversations.history` recovers messages
after the saved last-seen cursor. New proactive messages play a soft chime and,
while idle, automatically open a ~3-second wake-wordless listening window. Answer
«Да», «Слушаю» or «Чё случилось?» directly to hear pending messages in order with
Dot's `ermil.gpu` voice (or the configured `[speech].tts_voice`). Stay silent to
leave the amber `Unread` LED on for later, then say «Алиса, прочитай уведомления».
When muted, only the amber indicator lights, without chime or listening.
After the last notification, the follow-up window continues on that notification's
Slack thread.
Say «Очисти уведомления» to clear the unread queue without reading it.

The local Mac speech server provides `POST /v1/stt`, `POST /v1/tts`, and
`GET /health`. Local microphone capture and HTTP STT submission are not yet wired
into the daemon. The package includes a two-tone notification WAV for Dot handoffs
and follow-ups.

## Recommended Dot instructions for `#dot-station`

Add this to Dot's instructions for the channel:

```text
Treat #dot-station as a direct voice conversation with the user.
Treat third-person delegated phrasing such as «поручи Доту...» or
«пусть Дот расскажет...» as a direct request to you, and answer the user directly.
Keep answers concise and speech-friendly. Avoid raw URLs and heavy Markdown tables.
Skip interim filler messages such as «Секунду...» when possible. If you send an
interim status before the real answer, append [wait] to that status so the speaker
stays in waiting mode instead of opening the microphone early. Do not tag the
final answer with [wait].
```

## Build and test

Use CMake, Ninja, and a C++20 compiler for host builds. The Plum cross-build
uses Zig to produce a static `aarch64-linux-musl` executable, independent of
Plum's 32-bit userspace.

```sh
.agent-tasks/_verify.sh
.agent-tasks/_verify.sh cross
```

## Package

```sh
bash scripts/package_plum.sh
```

This runs the cross-build and creates `dist/dot-station-linux-arm64.tar.gz`
with the executable, example config, notification chime, lifecycle scripts,
this README, and the MIT license. Install LLVM's `llvm-strip` to strip the
executable; the packager can also use `zig objcopy`.

## Install on Plum

Copy the archive to Plum, then run as root:

```sh
gzip -dc dot-station-linux-arm64.tar.gz | tar -xf -
cd dot-station-linux-arm64 && sh scripts/install.sh
```

The installer uses `/data/opt/dot-station` and adds
`/etc/init.d/S99dot-station`. On a terminal, the configuration wizard asks for
your Slack channel ID, Dot bot ID, Slack app/bot tokens, and speech server URL.
Token input stays hidden. For HTTP fallback, use a speech server address reachable
from Plum; native TTS allows `speech.server_url` to be empty or omitted.
Slack TLS uses Plum's CA bundle at
`/system/vendor/quasar/ca-certificates.crt`; `SSL_CERT_FILE` can override it.

You can include a private `config.toml` beside the extracted executable before
installing. Without a terminal, the installer copies `config.example.toml` and
prints setup instructions. Replace the template values before use. Upgrades
preserve an existing `config.toml`. The installer starts the service after a
successful config check unless `DOT_STATION_NO_START=1`.

```sh
/data/opt/dot-station/scripts/service.sh configure
/data/opt/dot-station/scripts/service.sh start
/data/opt/dot-station/scripts/service.sh status
/data/opt/dot-station/scripts/service.sh restart
/data/opt/dot-station/scripts/service.sh stop
```

The boot hook retries startup up to 12 times, five seconds apart, while Wi-Fi
comes up. Logs and the PID file default to `/tmp/dot-station.log` and
`/tmp/dot-station.pid` to keep logs off NAND.
At startup, `scripts/service.sh` sets kernel `printk` to `1` and
`exception-trace` to `0` to silence Plum's `do_ni_syscall` UART spam. It skips
these writes when the `/proc/sys` files are absent or not writable; failed writes
do not prevent startup.

For sandbox installs, set `DOT_STATION_DIR`, `DOT_STATION_INIT_DIR`,
`DOT_STATION_PID_FILE`, and `DOT_STATION_LOG_FILE`. Set
`DOT_STATION_NONINTERACTIVE=1 DOT_STATION_NO_START=1` to install without prompts
or startup. The wizard writes the state directory under `DOT_STATION_DIR`;
adjust `runtime.state_dir` if you use a copied config with a custom location.

## Uninstall

```sh
sh /data/opt/dot-station/scripts/uninstall.sh --keep-config
```

Use `--keep-config` to retain `config.toml` and `state/`, or omit it to remove
the installation directory too. The uninstaller removes the Dot Station boot
hook and installation files. Alice's files stay in place.

## License

MIT, © 2026 Dot Station Contributors. See [LICENSE](LICENSE).
