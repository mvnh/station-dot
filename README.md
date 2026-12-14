# station-dot

`station-dot` is a compact static C++20 companion daemon for rooted Linux-based
Yandex Stations (Quasar `aarch64`). It pairs stock Alice with ChatGPT Dot over a
private Slack channel.

## Overview & Architecture

`station-dot` runs alongside stock Alice (`maind`):

- **Alice** handles household commands, smart-home control, music/AirPlay,
  timers, alarms, and general Q&A.
- **ChatGPT Dot** handles personal context, agentic research, long-running tasks,
  and proactive alerts through Slack.

The local 3-class hashed ML router selects `alice`, `dot_by_scope`, or
`dot_explicit`. It uses 16 384 hash buckets and 128 KiB of `float32` weights;
router errors and timeouts fail open to Alice. The loopback Uniproxy proxy
receives Alice's recognized speech and routes requests to Dot when appropriate.
The Slack bridge posts requests, receives replies through Socket Mode, and
cleans Slack formatting before speech playback.

Voice output uses the station's authenticated Uniproxy session for native 48 kHz
TTS: `ermil.gpu` for Dot and `shitova.gpu` for Alice handoffs and prompts.
Playback through ALSA `dmix` coexists with Alice and AirPlay. Wake-wordless
follow-up listening uses `maind --cli` and keeps the same Slack thread.

Proactive messages go into a persistent notification queue. While idle, the
station plays a chime and opens an auto-listen window; missed notifications
leave an amber `Unread` LED. `Unread` has the lowest LED priority, so it does
not override listening, speaking, or waiting indicators.

## Hardware & Model Compatibility

Verified on **Yandex Station Lite 2 (`Plum`, Linux 4.9.68 `aarch64`, firmware
`0.6.1.29`)**.

The core runtime is portable to other 64-bit Linux Quasar stations: the Slack
Socket Mode bridge, 3-class local ML intent router, Uniproxy loopback proxy,
native 48 kHz Uniproxy TTS, wake-wordless follow-up via `maind --cli`, and
proactive notification queue. Verification currently covers Plum.

The LED ring (`/sys/class/leds/plum:*`, `led_ring_fb`) and hardware button/mute
paths (`/dev/input/event0`, `/dev/input/event1`) in `PlumAdapter` are currently
Plum-specific. These hardware features degrade gracefully on other models;
model-specific LED and input support needs an adapter for that hardware.

**Android-based stations, such as Station Max / Duo Max, are not supported.**

## Before you start

- A supported Linux station with root access and SSH. See
  [hackalice.me](https://hackalice.me/) for rooting information for your model.
- A ChatGPT account with access to Dot and its Slack connection.
- A personal Slack account and Workspace. Slack's free tier is enough.
- A macOS or Linux build host with Git, a C++20 compiler, CMake, Ninja, Zig, and
  Python 3. The station needs network access to Slack and Yandex Uniproxy.

All commands below use repo-relative paths on the host and absolute paths on
the station. Replace `xapp-REPLACE_ME`, `xoxp-REPLACE_ME`, `C...`, `B...`,
`<dot-agent>`, and `<station-ip>` with your own values before using an example.

## Step 1 — Connect ChatGPT Dot to Slack

1. Create a personal Slack account and a Workspace, or use your existing personal
   Workspace.
2. Open your conversation with ChatGPT Dot. Ask Dot to provide the button or link
   to connect it to Slack, then follow that connection flow and authorize the Dot
   agent in your Workspace.
3. In Slack, create a dedicated **private channel**, for example `#dot-station`.
   Join it with the personal Slack account you will use for the app in Step 3.
4. Invite the connected Dot agent into the channel:

   ```text
   /invite @<dot-agent>
   ```

5. Add the instructions in Step 2, then send a short message in the channel and
   confirm that Dot replies there.

### Why a private channel and a User OAuth Token (`xoxp-`)

In Direct Messages, or when a request arrives from another bot token (`xoxb-`),
Dot detects API/bot messages and ignores them. The working voice bridge posts
on your behalf with a **User OAuth Token (`xoxp-`) in a private channel**, with
instructions for Dot to treat that channel as a private DM. This supports voice
requests and proactive alerts in the same conversation.

Step 3 creates a separate personal Slack App for `station-dot` to use. The Dot
agent you connected above supplies the replies; your personal app supplies the
Socket Mode connection and user-authorized Web API access.

## Step 2 — Configure Dot's instructions

Copy the Russian prompt below into Dot's instructions. If you chose another
channel name, replace `#dot-station` throughout the prompt.

The prompt tells Dot to answer manual and API messages as personal requests,
interpret delegated phrasing, keep replies suitable for speech, mark interim
statuses with `[wait]`, and send proactive notifications to both Slack and
ChatGPT. Dot shares memory across Slack and ChatGPT; the ChatGPT copy lets you
receive alerts and reply from the app while away from the station.

```text
Ты — Дот, мой персональный помощник. Приватный Slack-канал #dot-station — это
наш личный диалог, как личные сообщения. Дома я общаюсь с тобой через колонку:
она отправляет распознанную речь в этот канал от моего имени через Slack API
и зачитывает твои ответы вслух.

1. Отвечай на каждое моё сообщение в #dot-station: и на написанное вручную,
   и на отправленное от моего имени через Slack API. Считай оба способа
   полноценным личным обращением к тебе. Не требуй упоминания @Дот и не
   игнорируй запрос из-за того, что его передала колонка или интеграция.
   Продолжай текущий разговор в том же Slack-треде.

2. Формулировки в третьем лице — это прямые просьбы к тебе. Например,
   «поручи Доту найти…», «попроси Дота проверить…», «пусть он расскажет…»
   и «пусть Дот напомнит…» означают, что задачу выполняешь ты. Не предлагай
   мне самому обратиться к Доту и не пересылай просьбу другому помощнику.
   Если для задачи не хватает данных, задай короткий уточняющий вопрос.

3. Отвечай кратко, по существу и так, чтобы ответ было удобно слушать.
   По умолчанию используй русский язык и короткие предложения. Сначала дай
   результат или следующий шаг, затем нужные пояснения. Не вставляй сырые
   URL, громоздкие Markdown-таблицы и блоки кода, если я их не попросил.
   Если нужен подробный разбор, начни с краткого вывода; подробности дай
   по запросу. Обращайся ко мне напрямую.

4. По возможности пропускай промежуточные сообщения вроде «Секунду…»
   и «Сейчас проверю…». Если до готового ответа нужно отправить статус,
   добавь в конец этого сообщения точный маркер [wait]. Например:
   «Проверяю расписание и сроки. [wait]»
   Колонка уберёт маркер при озвучке и останется в режиме ожидания, не
   открывая микрофон раньше времени. Готовый ответ отправляй отдельным
   сообщением без [wait]. Если работа продолжается, помечай каждый
   промежуточный статус, а не только первый.

5. Дублируй ВСЕ проактивные уведомления в ДВА места: в Slack-канал
   #dot-station и в наш диалог в ChatGPT. Это относится к напоминаниям,
   результатам фоновых задач, важным обновлениям и другим сообщениям,
   которые ты отправляешь по своей инициативе. Не считай отправку только
   в один из каналов достаточной. Пиши само уведомление, а не только
   сообщение о том, что оно доступно в другом приложении. В Slack начинай
   новое проактивное уведомление отдельным сообщением в #dot-station,
   чтобы колонка могла поставить его в очередь.

6. Используй общую память и контекст нашего общения в Slack и ChatGPT.
   Дома я услышу уведомление через колонку, а вне дома получу его в
   приложении ChatGPT и смогу ответить оттуда. Считай ответ из любого
   из этих мест продолжением нашего личного разговора.
```

## Step 3 — Create a personal Slack App

### Create the app and enable Socket Mode

1. Open [api.slack.com/apps](https://api.slack.com/apps).
2. Select **Create New App → From scratch**. Give it a name such as
   `station-dot`, select your personal Workspace, and create the app.
3. Open **Settings → Socket Mode** and turn **Enable Socket Mode** **ON**.
4. Generate an **App-Level Token**, give it a name, and add the scope
   **`connections:write`**. Copy the `xapp-...` token as `SLACK_APP_TOKEN`.
   You can find app-level tokens again under **Settings → Basic Information →
   App-Level Tokens**.

Socket Mode delivers events over an outbound WebSocket connection; you do not
need to expose a public HTTP Request URL on the station.

### Add User Token Scopes

Open **Features → OAuth & Permissions → Scopes → User Token Scopes**.
Add the following under **User Token Scopes**, not Bot Token Scopes:

| User Token Scope | Purpose |
| --- | --- |
| `chat:write` | Send messages on your behalf. |
| `groups:history` | View messages in private channels, including recovery of missed replies. |
| `groups:read` | View basic information about private channels. |
| `im:history` | View messages in direct messages. |
| `im:read` | View basic information about direct messages. |

The `im:*` permissions belong to this app setup; use the private channel for
the station conversation as described in Step 1.

### Subscribe to private-channel events

1. Open **Features → Event Subscriptions** and turn **Enable Events** on.
2. Expand **Subscribe to events on behalf of users**.
3. Add **`message.groups`** so Socket Mode receives private-channel messages.
4. Save changes.
5. Go back to **OAuth & Permissions**, choose **Install to Workspace**, and
   authorize the app with the personal Slack account that joined `#dot-station`.
   If you change scopes after installing, reinstall the app to apply them.

Copy the **User OAuth Token** (`xoxp-...`) from the installed app. The runtime
and configuration wizard call this value **`SLACK_BOT_TOKEN`**, even though this
setup uses a user token. `station-dot` accepts both `xoxp-` and `xoxb-`; choose
`xoxp-` for the Dot interaction described here.

Keep these four values ready for the station's configuration wizard:

| Wizard field | Value |
| --- | --- |
| `SLACK_APP_TOKEN` | Your app-level `xapp-...` token with `connections:write`. |
| `SLACK_BOT_TOKEN` | Your **User OAuth Token**, `xoxp-...`. |
| `channel_id` | The dedicated private channel's ID, `C...`. |
| `dot_bot_id` | The connected **Dot agent's** bot ID, `B...`. |

### Find `channel_id` and `dot_bot_id`

1. Open `#dot-station` in Slack, click the channel name, and open **About**.
   Copy the channel ID at the bottom of the tab into `channel_id`.
2. On the host, from the repository root, run the zero-dependency Python probe
   with your app-level token:

   ```sh
   SLACK_APP_TOKEN='xapp-REPLACE_ME' python3 scripts/slack_probe.py
   ```

3. Send Dot a message in `#dot-station`. In the probe output, find **Dot's reply**
   and copy its `bot_id` (`B...`) into `dot_bot_id`. Check that the event's
   `channel` matches your channel ID. Use the Dot agent's ID, not your personal
   app's ID or your Slack user ID.
4. Stop the probe with Ctrl-C before running `station-dot` with the same app.

The runtime accepts replies only when both the channel and Dot bot ID match;
incorrect IDs will prevent replies from reaching the speaker.

## Step 4 — Build & Package on Host

Run the following from the repository root on macOS or Linux. Install CMake,
Ninja, a C++20 compiler, and Zig first, and make sure they are on `PATH`.
On macOS, use the Xcode Command Line Tools for `clang++`; Homebrew can supply
the remaining tools:

```sh
brew install cmake ninja zig llvm
```

On Linux, install your distribution's C++ build tools, CMake, and Ninja, plus
Zig. LLVM's `llvm-strip` is optional; the packager can also use `zig objcopy`.

### Host checks and station cross-build

```sh
.agent-tasks/_verify.sh
.agent-tasks/_verify.sh cross
```

Host builds produce `build-host/station-dot`; cross-builds produce
`build-plum/station-dot`. The host check builds and runs all CTest suites with
fakes and loopback sockets. The cross-build uses `zig c++`, CMake, and Ninja to
produce a static `aarch64-linux-musl` executable, independent of the station's
userspace libraries, including Plum's 32-bit `armhf` userspace. You do not need
to install a compiler on the station.

### Package

```sh
bash scripts/package_station.sh
```

This runs the cross-build and creates `dist/station-dot-linux-arm64.tar.gz`
with the executable, example config, notification chime, lifecycle scripts,
this README, and the MIT license.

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

### Retrain the local ML router (optional)

The package uses the checked-in router weights. To retrain for Russian voice
requests, edit `tools/router_train/requests.csv` and run:

```sh
python3 tools/router_train/train_router.py
.agent-tasks/_verify.sh
bash scripts/package_station.sh
```

The Python 3 trainer has no external dependencies. It exports
`src/router/ml_router_weights.hpp` and the Python/C++ parity fixture
`tests/golden/router_parity.json`; rebuild and repackage to use the new weights.

## Step 5 — Install, Configure, Run, and Uninstall on the Station

### Upload and unpack

The commands assume SSH on port `2222`; use the port configured when you rooted
your station. Substitute your station's address for `<station-ip>` before
running them.

Dropbear installations may have no `sftp-server`, so stream the archive through
SSH instead of using an SFTP-based transfer. On the **host**:

```sh
cat dist/station-dot-linux-arm64.tar.gz | ssh -p 2222 root@<station-ip> 'cat > /tmp/station-dot-linux-arm64.tar.gz'
ssh -p 2222 root@<station-ip>
```

In the **station's root shell**, unpack with `gzip` piped into BusyBox `tar`
(without a `-z` flag):

```sh
gzip -dc /tmp/station-dot-linux-arm64.tar.gz | tar -xf - -C /tmp
sh /tmp/station-dot-linux-arm64/scripts/install.sh --enable-uniproxy
```

The installer places the runtime under `/data/opt/station-dot` and adds
`/etc/init.d/S99station-dot` for daemon startup. In an interactive terminal it
runs the configuration wizard on first install, then starts the service after
a successful config check.

### Configure Slack and voice

To configure after a noninteractive install, or replace the current settings:

```sh
sh /data/opt/station-dot/scripts/service.sh configure
```

The wizard asks for `channel_id`, `dot_bot_id`, `SLACK_APP_TOKEN` (`xapp-...`),
and `SLACK_BOT_TOKEN` (use your **`xoxp-...` User OAuth Token**). Token input stays
hidden in a terminal. It writes `/data/opt/station-dot/config.toml` with
`chmod 600`, selects native Uniproxy TTS with `ermil.gpu`, and sets the state
directory to `/data/opt/station-dot/state`.

The wizard replaces the config; if you have customized other settings, reapply
them afterward. Ordinary upgrades preserve an existing `config.toml`.
You can also supply a private `config.toml` beside the extracted executable
before installation. Without a terminal or a supplied config, the installer
copies `config.example.toml` and prints setup instructions; replace the template
values or run the wizard before starting the service.

Slack TLS uses `/system/vendor/quasar/ca-certificates.crt` by default.
**The installer and Uniproxy hook never modify this CA bundle.**
`SSL_CERT_FILE` can select another CA bundle; certificate verification remains
enabled.

### Start and manage the service

After configuration, start the daemon, or restart it if the installer already
started it with earlier settings:

```sh
sh /data/opt/station-dot/scripts/service.sh start
sh /data/opt/station-dot/scripts/service.sh status
sh /data/opt/station-dot/scripts/service.sh restart
sh /data/opt/station-dot/scripts/service.sh stop
```

Choose the command you need; `stop` leaves the daemon stopped. `status` reports
the process state. To validate the configuration or run in the foreground:

```sh
/data/opt/station-dot/station-dot --check-config /data/opt/station-dot/config.toml
/data/opt/station-dot/station-dot --run /data/opt/station-dot/config.toml
```

Stop the service before running a foreground instance. Logs and the PID file
default to `/tmp/station-dot.log` and `/tmp/station-dot.pid`, keeping verbose
logs off NAND. The boot hook retries daemon startup up to 12 times, five seconds
apart, while Wi-Fi comes up.

At startup, `scripts/service.sh` sets kernel `printk` to `1` and
`exception-trace` to `0` to silence Plum's `do_ni_syscall` UART spam. It skips
these writes when the `/proc/sys` files are absent or not writable; failed writes
do not prevent startup.

### How the reversible Uniproxy hook works

`--enable-uniproxy` creates `/tmp/station-dot-quasar.cfg` with `uniProxyUrl`
pointing at the local proxy on port `18080`. It uses a non-destructive
`mount --bind` over `/system/vendor/quasar/quasar.cfg`; the original system
file stays intact. The hook preserves the firmware's protocol setting. Add
`--json-api` to the install command only if you need to select the JSON API.
On the verified Plum model, the hook restarts stock `maind --plum` through its
launcher so it reads the overlaid configuration.

The installation on `/data` persists, but the bind mount disappears on reboot,
returning Quasar to its stock config. The daemon's boot hook does not reapply
the Uniproxy mount. After a reboot, restore voice routing with:

```sh
sh /data/opt/station-dot/scripts/uniproxy_hook.sh enable
sh /data/opt/station-dot/scripts/service.sh start
sh /data/opt/station-dot/scripts/uniproxy_hook.sh status
```

You can omit `--enable-uniproxy` during installation if you manage the hook
yourself. Hardware integration and the stock `maind` restart command above
target Plum; other Linux Quasar models may need model-specific setup.

For sandbox installs, set `STATION_DOT_DIR`, `STATION_DOT_INIT_DIR`,
`STATION_DOT_PID_FILE`, and `STATION_DOT_LOG_FILE`. Set
`STATION_DOT_NONINTERACTIVE=1 STATION_DOT_NO_START=1` to install without prompts
or startup. The wizard writes the state directory under `STATION_DOT_DIR`;
adjust `runtime.state_dir` if you use a copied config with a custom location.

### Uninstall and return to stock Alice

In the station's root shell, run:

```sh
sh /data/opt/station-dot/scripts/uninstall.sh
```

The uninstaller stops `station-dot`, unmounts the temporary Quasar bind mount,
removes its `/tmp` overlay, and restarts stock `maind --plum` so Alice uses the
original upstream connection. It removes `/etc/init.d/S99station-dot` and
`/data/opt/station-dot`, including config and queued notifications. The default
hook leaves Alice's original system config and CA bundle intact; the temporary
mount also auto-reverts on reboot and will not return after uninstalling.

To remove the runtime but retain `config.toml` and `state/` for a later install,
use `sh /data/opt/station-dot/scripts/uninstall.sh --keep-config` instead.

## Voice UX Quick Reference

The local router targets Russian voice requests. Start a new request with
«Алиса» as usual; follow-up and notification auto-listen windows do not require
a wake word.

| Action | Say or do |
| --- | --- |
| Delegate a task to Dot | «Алиса, попроси Дота…» or «Алиса, поручи Доту…». |
| Call Dot before giving a task | «Алиса, позови Дота». Alice asks «Что передать Доту?», then listens without a wake word. |
| Use automatic scope routing | Ask about personal context, study, or career for Dot; household commands and general questions stay with Alice. Errors and timeouts pass the request to Alice. |
| Continue a Dot answer | After playback, say «А подробнее?» during the ~3-second wake-wordless window. Follow-up turns use the same Slack thread. |
| End a conversation | Stay silent, or say «Спасибо», «Пока», «Бывай», or «Отбой» for a silent close. |
| Hear a new proactive alert | After the chime, answer «Да», «Слушаю», or «Чё случилось?» in the ~3-second wake-wordless window. |
| Read missed alerts | With the amber `Unread` LED on, say «Алиса, прочитай уведомления». |
| Discard unread alerts | Say «Алиса, очисти уведомления». |

### Dialog and speech details

After a bare «Позови Дота», the next utterance goes to Dot without
reclassification. Say «отмена» to cancel, or let the 15-second task window
expire. The prompt does not post an empty message to Slack.

After each successful final Dot reply finishes playing and no reply segments
remain queued, the station opens native wake-wordless listening via
`maind --cli`. It times out after about 3 seconds of silence and stays open
while you speak. A 15-second follow-up dialog window tracks the Slack thread;
it does not mean 15 seconds of microphone silence. Follow-ups play a soft chime
instead of a spoken handoff. Household commands still go to Alice, and Alice's
native listening ring stays available during the window. Auto-listening is
skipped on TTS/playback errors or when muted.

Interim statuses tagged with `[wait]` (case-insensitive), short Russian hold-on
phrases such as «Секунду.», and continuation promises such as «сейчас перепроверю»
are spoken with `[wait]` stripped. The purple waiting LED stays on until the
real answer arrives, without opening follow-up listening early.

Dot uses `[speech].tts_voice` (default `ermil.gpu`), with native 48 kHz PCM
wrapped as WAV for playback without resampling. If Uniproxy rejects the voice
with a `System.*` error, Dot retries once with `shitova.gpu`. An optional
`[speech].server_url` enables HTTP speech fallback.

### Proactive notification delivery

`station-dot` saves proactive Dot messages in
`/data/opt/station-dot/state/notifications.json` by default
(`runtime.state_dir/notifications.json` for a custom state directory).
On startup, it uses `conversations.history` to recover messages after the saved
last-seen cursor.

New proactive messages play a soft chime and, while idle, open a ~3-second
wake-wordless listening window. An affirmative reply reads pending messages
in order with Dot's voice. Stay silent to leave the amber, lowest-priority
`Unread` indicator on for later. When muted, only the amber indicator lights,
without chime or listening. After the last notification, the follow-up window
continues on that notification's Slack thread.

The package includes a two-tone notification WAV for Dot handoffs and follow-ups.
Dot's instructions in Step 2 also request a ChatGPT copy of proactive alerts,
so you can receive them and reply while away from home.

## License

MIT. See [LICENSE](LICENSE).
