# station-dot

`station-dot` is a compact static C++20 companion daemon for rooted Linux-based
Yandex Stations (Quasar `aarch64`). It pairs stock Alice with ChatGPT Dot over a
private Slack channel. Alice keeps household commands, music, timers, and
smart-home control; Dot handles personal context, research, and longer tasks.

## Hardware & Model Compatibility

Verified on **Yandex Station Lite 2 (`Plum`, Linux 4.9 `aarch64`, firmware
`0.6.1.29`)**.

The core runtime is portable to other 64-bit Linux Quasar stations: the Slack
Socket Mode bridge, 3-class local ML intent router, Uniproxy loopback proxy,
native 48 kHz Uniproxy TTS, wake-wordless follow-up via `maind --cli`, and
proactive notification queue. Verification currently covers Plum.

The LED ring (`/sys/class/leds/plum:*`, `led_ring_fb`) and hardware button/mute
paths (`/dev/input/event0`, `/dev/input/event1`) in `PlumAdapter` are currently
Plum-specific. These hardware features degrade gracefully on other models;
model-specific LED and input support needs an adapter for that hardware.

## Voice and routing

Run `station-dot --run <config.toml>` to receive Dot replies through Slack Socket
Mode, clean Slack formatting, and synthesize speech through the active
authenticated Uniproxy session. Dot uses `[speech].tts_voice` (default
`ermil.gpu`), with native 48 kHz PCM wrapped as WAV for playback without
resampling. If Uniproxy rejects the voice with a `System.*` error, Dot retries
once with `shitova.gpu`. An optional `[speech].server_url` enables HTTP speech
fallback.

The local hashed ML intent router classifies requests as `alice`, `dot_by_scope`,
or `dot_explicit`, with 16 384 hash buckets and 128 KiB of `float32` weights.
Train the weights with `python3 tools/router_train/train_router.py`. Router errors
and timeouts fail open to Alice.

Say «Позови Дота» without a task and Alice asks «Что передать Доту?» using
`shitova.gpu`, then opens wake-wordless listening. The next utterance goes to Dot
without reclassification. Say «отмена» to cancel, or let the 15-second task window
expire. The prompt does not post an empty message to Slack.

After each successful final Dot reply finishes playing and no more reply segments are
queued, `station-dot` opens the station's native wake-wordless listening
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

## Proactive notifications

`station-dot` saves proactive Dot messages in a persistent queue at
`state_dir/notifications.json`. On startup, it uses `conversations.history` to
recover messages after the saved last-seen cursor. New proactive messages play a soft chime and,
while idle, automatically open a ~3-second wake-wordless listening window. Answer
«Да», «Слушаю» or «Чё случилось?» directly to hear pending messages in order with
Dot's `ermil.gpu` voice (or the configured `[speech].tts_voice`). Stay silent to
leave the amber `Unread` LED on for later, then say «Алиса, прочитай уведомления».
When muted, only the amber indicator lights, without chime or listening.
After the last notification, the follow-up window continues on that notification's
Slack thread.
Say «Очисти уведомления» to clear the unread queue without reading it.

The package includes a two-tone notification WAV for Dot handoffs and follow-ups.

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

Use CMake, Ninja, and a C++20 compiler for host builds. The cross-build uses Zig
to produce a static `aarch64-linux-musl` executable, independent of the station's
userspace libraries, including Plum's 32-bit userspace.

```sh
.agent-tasks/_verify.sh
.agent-tasks/_verify.sh cross
```

Host builds produce `build-host/station-dot`; cross-builds produce
`build-plum/station-dot`. The host check runs all six CTest suites with fakes and
loopback sockets.

## Package

```sh
bash scripts/package_station.sh
```

This runs the cross-build and creates `dist/station-dot-linux-arm64.tar.gz`
with the executable, example config, notification chime, lifecycle scripts,
this README, and the MIT license. Install LLVM's `llvm-strip` to strip the
executable; the packager can also use `zig objcopy`.

Archive layout:

```text
station-dot-linux-arm64/
  station-dot
  config.example.toml
  assets/notification.wav
  scripts/install.sh
  scripts/uninstall.sh
  scripts/service.sh
  scripts/uniproxy_hook.sh
  README.md
  LICENSE
```

## Install on a station

Copy the archive to your rooted station, then run as root:

```sh
gzip -dc station-dot-linux-arm64.tar.gz | tar -xf -
cd station-dot-linux-arm64
sh scripts/install.sh --enable-uniproxy
```

The installer uses `/data/opt/station-dot` and adds
`/etc/init.d/S99station-dot`. On a terminal, the configuration wizard asks for
your Slack channel ID, Dot bot ID, and Slack app/bot tokens. Token input stays
hidden. The generated config selects native Uniproxy TTS with `ermil.gpu`.
Slack TLS uses the default Yandex Station CA bundle at
`/system/vendor/quasar/ca-certificates.crt`; `SSL_CERT_FILE` can override it.

`--enable-uniproxy` points `uniProxyUrl` at the local proxy on port 18080 through
a bind mount of `/tmp/station-dot-quasar.cfg` over the Quasar config. The original
system file stays intact. The hook restarts `maind --plum` on the verified model
and preserves the firmware's protocol setting; add `--json-api` only if you need
to select the JSON API. The temporary bind mount lasts until reboot; after a
reboot, run `sh /data/opt/station-dot/scripts/uniproxy_hook.sh enable` to restore
it. Omit `--enable-uniproxy` if you manage the hook yourself.

You can include a private `config.toml` beside the extracted executable before
installing. Without a terminal, the installer copies `config.example.toml` and
prints setup instructions. Replace the template values before use. Upgrades
preserve an existing `config.toml`. The installer starts the service after a
successful config check unless `STATION_DOT_NO_START=1`.

```sh
/data/opt/station-dot/scripts/service.sh configure
/data/opt/station-dot/scripts/service.sh start
/data/opt/station-dot/scripts/service.sh status
/data/opt/station-dot/scripts/service.sh restart
/data/opt/station-dot/scripts/service.sh stop
```

The boot hook retries startup up to 12 times, five seconds apart, while Wi-Fi
comes up. Logs and the PID file default to `/tmp/station-dot.log` and
`/tmp/station-dot.pid` to keep logs off NAND.
At startup, `scripts/service.sh` sets kernel `printk` to `1` and
`exception-trace` to `0` to silence Plum's `do_ni_syscall` UART spam. It skips
these writes when the `/proc/sys` files are absent or not writable; failed writes
do not prevent startup.

For sandbox installs, set `STATION_DOT_DIR`, `STATION_DOT_INIT_DIR`,
`STATION_DOT_PID_FILE`, and `STATION_DOT_LOG_FILE`. Set
`STATION_DOT_NONINTERACTIVE=1 STATION_DOT_NO_START=1` to install without prompts
or startup. The wizard writes the state directory under `STATION_DOT_DIR`;
adjust `runtime.state_dir` if you use a copied config with a custom location.

## Uninstall

```sh
sh /data/opt/station-dot/scripts/uninstall.sh --keep-config
```

Use `--keep-config` to retain `config.toml` and `state/`, or omit it to remove
the installation directory too. The uninstaller stops `station-dot`, disables
the Uniproxy hook, and removes the boot hook and installation files. With the
default bind-mount setup, disabling the hook unmounts the temporary config,
removes the overlay, and restarts `maind --plum` so Alice uses the original
upstream connection. Alice's system files stay in place.

## License

MIT. See [LICENSE](LICENSE).
