# Music Assistant local audio

Play Music Assistant audio through the machine's own speakers, USB DAC or amplifier using ALSA, PipeWire or PulseAudio.

This repository packages a pinned upstream [`sendspin-cpp-cli`](https://github.com/Sendspin/sendspin-cpp-cli) with a player manager and optional web UI. Docker Compose and the Home Assistant app in `local_audio/` use the same image.

The image runs as root, like the Open Home Foundation's other app images. Under
Compose the player alone can run as a regular user, see
[Running the player as a regular user](#running-the-player-as-a-regular-user).

Discovery and playback are local-network only. There is no reverse-proxy,
HTTPS or overlay-network story, and deployments other than Docker Compose and
the Home Assistant app are not supported.

## Quickstart with Docker Compose

```sh
docker compose up -d
docker compose logs -f
```

Music Assistant discovers the player over mDNS and connects back in on port
8928, which is why the container needs `network_mode: host`. Once the log reads

```
I cli: sendspin-cli 1.0.1 listening on port 8928 as "Living Room" (output: default, mDNS: dns_sd (avahi-compat))
I mdns: advertising _sendspin._tcp. as "Living Room" on port 8928 (path /sendspin)
```

the player is waiting to be picked up in Music Assistant's Sendspin provider,
which then has to pair with it before it can play — see [Pairing](#pairing).

## Basic Mode and Advanced Mode

**Basic Mode** runs one player without needing the web UI. Choose its output in the Home Assistant app's **Audio** panel or use `SENDSPIN_OUTPUT` under Compose.

**Advanced Mode** is optional. On Home Assistant OS (HAOS), use **Open Web UI** through Ingress. Under standalone Compose, open `http://127.0.0.1:8096` on the host and [enable write access](#standalone-write-access). Choose **Guided setup** to open the Setup Wizard, test outputs and promote to Advanced Mode. Signing in alone does not change modes.

- **Multi-Player & Line-In:** Use **Players & Inputs** to give rooms separate players and share capture sources with Music Assistant.
- **Sound Cards & Custom Sinks:** With PulseAudio, switch profiles, split multichannel outputs into mono or stereo sinks, or combine outputs. Profile changes affect everyone using that audio server.
- **`default.pa` import:** Mount your existing file read-only and set `DEFAULT_PA_PATH` to its path inside the container. Scan with write access, review the proposed sinks and disable the original entries manually after import to avoid duplicates. HAOS does not mount the host file by default.
- **12V Triggers & Webhooks:** Switch an amplifier with playback using a relay board or a virtual board with on/off webhook URLs.
- **USB HID DAC Buttons:** Enable supported hardware controls for the DAC. Under Compose, pass through its input event device, not a keyboard.
- **Home Assistant MQTT Discovery:** Configure your broker in **Settings & MQTT** or use the `MQTT_*` examples in [docker-compose.yml](docker-compose.yml). Environment values override saved settings.
- **Troubleshooting:** Follow live logs, check **Stats for Nerds** per player or export redacted diagnostics with progress over server-sent events (SSE). Review the JSON before sharing.

### Standalone write access

The web UI defaults to loopback and read-only access. Mutations, `default.pa` scans and all diagnostics endpoints require write access. Keep the listener local: even with a token, status and logs are public and HTTP does not encrypt credentials.

- **Token:** Uncomment `WEB_ADMIN_TOKEN` in [docker-compose.yml](docker-compose.yml), supply a long random value through the Compose environment outside version control and recreate the container with `docker compose up -d`. Sign in with that token and sign out when finished. This is not the Music Assistant pairing token.
- **Single-user host:** Set `WEB_ALLOW_LOCAL_ADMIN: "true"` instead to let any local client write without a password. Without a token, startup fails unless `WEB_HOST` is `127.0.0.1` or `::1`.

API clients can send `Authorization: Bearer <token>` or `POST /api/auth/login` with `{"token":"<token>"}` for an HttpOnly, SameSite=Strict session cookie. Check `GET /api/auth/status` and end the session with `POST /api/auth/logout`. In token mode, `GET /api/status` reports `auth_required: true`, `authenticated: false` and `read_only: true` until the request is authenticated.

If MQTT is enabled, either write opt-in allows MQTT commands independently of browser sign-in. Restrict who can publish to command topics on your broker. Standalone web settings do not change HAOS Ingress.

### Compose environment

These environment variables are all optional:

| Variable | Default | Meaning |
| --- | --- | --- |
| `SENDSPIN_NAME` | `Local Audio` | Name shown in Music Assistant |
| `SENDSPIN_OUTPUT` | `default` (`pulse` with bundled PulseAudio) | Where the audio goes, see below |
| `PULSE_MODE` | `none` (`host` if `PULSE_SERVER` is set) | Use direct ALSA or native PipeWire, a host socket, or [bundled PulseAudio](#pulseaudio) |
| `MOCK_HARDWARE` | `false` | Simulate audio cards and trigger boards for UI testing |
| `SENDSPIN_LOG_LEVEL` | `info` | `none`, `error`, `warn`, `info`, `debug`, `verbose` |
| `SENDSPIN_SERVER` | unset | Dial out to one server instead of being discovered |
| `SENDSPIN_BUFFER_MS` | unset (the player uses 100) | How much audio the output keeps buffered, `10`–`2000` |
| `SENDSPIN_SOCKET_DIR` | `/run/sendspin-cli/socket` | Directory in the container where the player creates `control.sock`, Compose only |
| `SENDSPIN_PORT` | unset (the player uses `8928`) | The port the player listens on, `1024`–`65535` |
| `WEB_HOST` | `127.0.0.1` | Web bind address, Compose only. `0.0.0.0` exposes status and logs on all IPv4 interfaces without authentication. |
| `WEB_PORT` | `8096` | Web API port, `1`–`65535`, Compose only. If the port is busy, playback starts without the web API. |
| `SENDSPIN_USER_ID` | unset (root) | Run the player as this user, `1`–`65534`, Compose only |
| `SENDSPIN_USER_GROUP` | `SENDSPIN_USER_ID` | Its group, Compose only |
| `SENDSPIN_HOOK_START` | unset | A command run when a stream starts |
| `SENDSPIN_HOOK_STOP` | unset | A command run when a stream stops |
| `SENDSPIN_ALLOW_UNPAIRED` | `false` | `true` lets any server play without pairing |
| `SENDSPIN_INPUT` | unset | Stream a capture device to the server, see [Streaming an input](#streaming-an-input) |
| `SENDSPIN_LOCAL_PAIRING` | `false` | `true` serves the pairing token on one address, see [Pairing](#pairing) |
| `SENDSPIN_LOCAL_PAIRING_ADDRESS` | unset | The one address the token is served on; required when the above is `true` |
| `SENDSPIN_LOCAL_PAIRING_PORT` | `8929` | The port it is served on, `1024`–`65535` |
| `SENDSPIN_AUDIO_FORMAT` | unset | Pin a preferred `<codec>:<rate>:<depth>:2`, Compose only |
| `SENDSPIN_KEEP_OUTPUT_ALIVE` | unset (off) | Seconds, `0`–`3600`, to keep an ALSA output playing silence after a stream, Compose only |
| `SENDSPIN_RELEASE_DEVICE` | `false` | `true` closes an ALSA device between streams, Compose only |
| `SENDSPIN_ALSA_MIXER` | unset | An ALSA hardware mixer, `<card>:<control>`, to drive for volume, Compose only |
| `SENDSPIN_ALSA_MIXER_CURVE` | unset (`spec`) | `spec` or `cubic`, how volume maps onto that mixer, Compose only |

`SENDSPIN_BUFFER_MS` is how much audio the backend keeps queued up. Raise it
where the sound breaks up on a busy or slow machine, at the cost of a longer
wait when a track starts or is seeked; the Home Assistant app offers the same
setting as **Audio buffer**. A value that is not a whole number between 10 and
2000 stops the container rather than reaching the player, so a typo here is a
line in the log and, under the restart policy, a container that keeps retrying
it — not a player quietly running on a figure nobody meant.

`SENDSPIN_HOOK_START` and `SENDSPIN_HOOK_STOP` are for switching something on
while the music plays — an amplifier relay, a light. Each is a shell command,
run through `sh -c` inside this container every time a stream starts or ends:

```yaml
SENDSPIN_HOOK_START: curl -fsS -X POST http://192.168.1.20/relay/0?turn=on
SENDSPIN_HOOK_STOP: curl -fsS -X POST http://192.168.1.20/relay/0?turn=off
```

The command runs with what the container has — `curl` and `jq` come with the Home
Assistant base image this is built on, alongside a small Debian userland — not the
host's tools, and not the host's network stack unless the container has
`network_mode: host` as the shipped Compose file does. It does not hold up
playback: the player starts it and carries on, and a command that exits non-zero
is a warning in the log rather than a player that stops. Its output goes to the
log too.

What the event was arrives in the environment:

| Variable | Set when |
| --- | --- |
| `SENDSPIN_EVENT` | always, as `start` or `stop` |
| `SENDSPIN_SERVER_ID`, `SENDSPIN_SERVER_NAME` | the server said who it was |
| `SENDSPIN_SERVER_URL` | `SENDSPIN_SERVER` is set and the stream came from the server it dialled |
| `SENDSPIN_CLIENT_ID` | always, as this player's client id |
| `SENDSPIN_CLIENT_NAME` | always, as the player's name |

Anything unknown for an event is unset rather than empty, so `[ -n "$SENDSPIN_SERVER_ID" ]`
means what it looks like. To read one of them inside a command written in
`docker-compose.yml`, double the dollar — `$$SENDSPIN_EVENT`. A single `$` is
expanded by `docker compose` itself before the container starts, so the hook is
handed an empty string, and a command that quietly does nothing is a hard fault to
track down. The Home Assistant app offers the same two as
**Command to run when playback starts** and **…stops**, and its AppArmor profile
had to be widened to let the player exec anything at all before they would work;
the section on the app below covers what that grants.

The last five variables in the table are deliberately Compose-only, and the
Home Assistant app has no field for them.

`SENDSPIN_AUDIO_FORMAT` is for the DAC that will only play one shape properly.
It moves that format to the front of the list this player advertises, so a
server encodes to it in preference to anything else; everything the device takes
is still offered behind it. The sharp edge is that a format the output cannot
advertise is a refusal to start rather than a fallback, and under the shipped
`docker-compose.yml`'s `restart: unless-stopped` that is a container looping on
the same refusal. Use `2` channels for stereo, `6` for 5.1 or `8` for 7.1. Pick from the formats in the `Advertising N formats` line the player logs at start: `sendspin-cli -l` reports what the device takes, not what the player offers.
The app has no such DAC to hold: it plays through Home Assistant's
PulseAudio, which converts.

The other four act on an ALSA output and nothing else, and the app always plays
through PulseAudio:

- `SENDSPIN_KEEP_OUTPUT_ALIVE` is for an HDMI or S/PDIF receiver that needs
  seconds to re-lock, and swallows the start of each stream while it does. The
  output plays silence for that long after a stream ends, then stops, so the
  receiver can still go to standby. `SENDSPIN_RELEASE_DEVICE` turns it off.
- `SENDSPIN_RELEASE_DEVICE=true` closes the device at each stream end and
  reopens it at the next, for a `hw:` DAC shared with another player on the
  host. Another app can take it in between; the player then goes without
  audio until the device is free, retrying in the background, and picks up
  within the same stream once it is.
- `SENDSPIN_ALSA_MIXER` drives a hardware mixer, such as `0:Master`, for volume
  and mute instead of scaling the audio in software. `SENDSPIN_ALSA_MIXER_CURVE`
  picks how the volume maps onto it: `spec` by default, or `cubic` to track
  alsamixer's slider. The player refuses to start with a mixer it cannot open,
  or with an output that is not ALSA.

`SENDSPIN_ID` is gone. Up to 0.3 it chose the identity a server files volume,
group membership and pairing under; that identity is now the public half of a
keypair the player generates on first start and keeps in `/data/state`, and
upstream refuses to have it chosen. A Compose file that still sets it starts
the player anyway, with one line in the log saying the value is ignored.

To run two of these on one machine, give each container its own `/data` volume,
which is what gives each its own keypair. Two players sharing one volume share
one identity, and every server-side setting lands on whichever connected last.
Both also need `network_mode: host`, so the second one needs its own
`SENDSPIN_PORT` (the default is 8928). To use both web APIs, give each player
a distinct `WEB_PORT`, for example `8096` and `8097`.

Each container's bundled `avahi-daemon`
would be another responder on port 5353, so on a host that runs Avahi mount its
bus into both, and on one that does not, point the second player at its server
with `SENDSPIN_SERVER` instead of having it discovered, see
[Discovery, Avahi and D-Bus](#discovery-avahi-and-d-bus).

The two sound-server backends also read the environment their own client
libraries define — `PULSE_SERVER`, `PULSE_COOKIE` and `PIPEWIRE_REMOTE` — which
the sections below cover.

## Pairing

Since player 0.4, every connection is Noise-encrypted and a server has to **pair** with the player once before it may play. An unpaired server can connect but stays idle, and `sendspin-cli status` shows `trust: unpaired` for it.

Player v1.1.0 requires a server that speaks Sendspin 1.0.0-rc1 and sends valid group IDs. In Music Assistant, that means a Sendspin provider built on aiosendspin 11 or later.

There are three ways in:

- **The pairing token.** Print it and paste it into Music Assistant where it
  asks to pair a player with a token:

  ```sh
  docker compose exec local-audio sendspin-cli pair-token \
      --control-socket /run/sendspin-cli/socket/control.sock
  ```

  The socket has to be named: the container sets no `$XDG_RUNTIME_DIR` for the
  player's default to be found under, and `status` and `pair` need it too. The
  path is `$SENDSPIN_SOCKET_DIR/control.sock`, as above with the default directory.

  While nothing is paired the player also logs it once at startup, on a line
  that starts `No server is paired yet. Pairing token`.
- **A 6-digit code.** Ask Music Assistant to pair with a code; the player makes
  one up for that attempt and logs it as `*** Pairing code: 123456 ***`, and
  `sendspin-cli status` shows it as `pairing code:`. Type it into Music
  Assistant.
- **`SENDSPIN_ALLOW_UNPAIRED=true`** skips pairing entirely, and lets any server
  on the network play. It renders as `allow-unpaired = true`, and anything but
  `true` or `false` stops the container with a line naming the value.
- **Local pairing.** `SENDSPIN_LOCAL_PAIRING=true` serves the token over HTTP
  on `SENDSPIN_LOCAL_PAIRING_ADDRESS` and `SENDSPIN_LOCAL_PAIRING_PORT`, and
  advertises the port to every server that connects, so a Music Assistant that
  can reach that address fetches the token and pairs by itself. It answers only
  peers on that address's own subnet or on this host, and stops serving, and
  advertising, once a server has paired. It renders as
  `pairing-token-endpoint = <address>:<port>`. Anything that can reach the
  address can pair with this player, so it must be one only Music Assistant's
  host can reach; there is no default here for that reason, and `true` with no
  address stops the container. While it is on, the token is not logged at
  startup. The Home Assistant app turns this on by itself, on Home Assistant
  OS's internal network.

**Treat the token like a password.** It does not change for as long as `/data`
is kept, and anyone who has it can pair a server with this player. It stops
being logged once a server is paired.

There is no static pairing code option. A static code needs someone to run
`sendspin-cli pair confirm` for each attempt, which is a gesture a container has
no one to make, and the token covers the same need.

Upstream's [Pairing a Player](https://github.com/Sendspin/sendspin-cpp-cli/wiki/Pairing-a-Player)
page covers all of it in more detail.

## Streaming an input

`SENDSPIN_INPUT` makes the player a Sendspin source as well: Music Assistant lists
it under Live Inputs once it is paired, and capture runs only while something
plays it. The value is upstream's `--input`, such as `hw:1,0`, `pulse:<source>`,
`pipewire:<node>`, or `tone` for a test tone; `sendspin-cli -l` lists what this
container can capture. A device that cannot be opened stops the container, the
same as an output.

A bare `pulse` follows the server's default source, which on a machine with no
microphone or line-in is the monitor of its output. That streams the machine's
own audio to the server, so name the source if you are not sure.

## Choosing an output

The image builds five of the player's backends: `null`, `stdout`, `alsa`,
`pulse` and `pipewire`. `SENDSPIN_OUTPUT` is read in the order upstream
documents — a reserved name first, then `<backend>:<device>` split on the first
colon, then anything else as an ALSA PCM name. So `null` discards the audio,
which is useful for checking that discovery works before wiring up a sound card;
`pulse` and `pipewire` reach a sound server; and `default`, `hw:1,0`
or any other unclaimed name is an ALSA PCM.

To see what the container can reach:

```sh
docker exec ma-local-audio sendspin-cli -l
```

It lists the ALSA PCMs, and — where a server is reachable — that server's sinks
or nodes as well, under the `-o pulse:<sink>` and `-o pipewire:<node>` forms
that name them. Set `SENDSPIN_OUTPUT` to one of those names.

### ALSA

The image ships no `/etc/asound.conf`. As a Home Assistant app it gets one
from the Supervisor, which routes `default` to Home Assistant's PulseAudio;
under Compose there is none, so `default` is ALSA's own default over `/dev/snd`
— usually the first card, not whatever the host routes its audio through. Name
the card explicitly if that is not the one you want, for example `hw:1,0`.

An ALSA device that disappears while a stream is playing is reopened by the
player rather than being lost until the next track;
[When the output goes away mid-stream](#when-the-output-goes-away-mid-stream)
covers what that looks like in a log and how long it keeps trying.

### PulseAudio

- **`PULSE_MODE=none`** starts no server. Use this for direct ALSA or native PipeWire.
- **`PULSE_MODE=bundled`** runs PulseAudio inside the container against `/dev/snd`. Leave `SENDSPIN_OUTPUT` unset to use `pulse` and do not mount a host socket. The manager and players use `unix:/run/pulse/native`. HAOS always uses Home Assistant Audio instead.
- **`PULSE_MODE=host`** uses the host's server. Bind-mount its socket, set `PULSE_SERVER=unix:/run/pulse/native` and choose `SENDSPIN_OUTPUT=pulse` for the server default or `pulse:<sink>` for a specific output. See the socket and cookie examples in [docker-compose.yml](docker-compose.yml).

For bundled audio, `PA_SAMPLE_RATE` accepts whole numbers from 8000 to 384000 Hz (default 48000). `PA_SAMPLE_FORMAT` accepts `s16le`, `s24le` (default), `s24-32le`, `s32le` or `float32le`.

A per-user socket lives under that user's `XDG_RUNTIME_DIR`, which is `0700`,
and that is usually less of an obstacle than it looks: the bind mount is
resolved by the Docker daemon, which is root, and the container itself runs as
root with `CAP_DAC_OVERRIDE`. Neither the mode nor the uid is what bites. What
does, on a Fedora or RHEL host, is SELinux — a bind mount of a host path needs
`:z` (or `:Z`) on it, or the container is denied the socket with no explanation
worth the name. Under rootless Docker or `userns-remap` the `0700` becomes real,
and there a system-wide PulseAudio is the way out.

The client also needs the cookie that authenticates it, mounted and named in
`PULSE_COOKIE`, unless the socket is configured `auth-anonymous=1`.

### PipeWire

The same shape: bind-mount the host's PipeWire socket, name it in
`PIPEWIRE_REMOTE` — a value starting with `/` is taken as an absolute socket
path rather than a name — and set `SENDSPIN_OUTPUT` to `pipewire`, or
`pipewire:<node>`. Mounting the whole runtime directory and setting
`XDG_RUNTIME_DIR` works too, and is what a bare remote name resolves against;
reach for it if the absolute form is ignored. The SELinux note above applies
here as well.

On a PipeWire host, `pipewire` and `pulse` reach the same server — `pipewire-pulse`
is on every PipeWire desktop, and a libpulse client goes through it. What the
native one adds, in [upstream's own
account](https://github.com/Sendspin/sendspin-cpp-cli#choosing-an-output), is
that only a native client can name a *node*: `pipewire-pulse` presents sinks, which
is a compatibility view of the graph rather than the graph. It also has no
compatibility layer in the audio path at all. The case where it is the only
route is narrower than it sounds — a machine running PipeWire with
`pipewire-pulse` not installed, where a libpulse client has nothing to connect
to.

### Upgrading from 0.1.9 or earlier

Only Compose deployments are affected, and only those setting `SENDSPIN_OUTPUT`
to exactly `pulse` or `pipewire`. Those two names used to fall through to ALSA's
plugin PCMs of the same name; they now select the native backends, which reach
the same server directly without an ALSA plugin layer (this image no longer
bundles `libasound2-plugins`). The player says so in its log at every start, and
nothing needs changing to keep working.

The Home Assistant app is unaffected: it offers no output option, and the
`pulse` it plays to is its own choice rather than a name a user wrote, so it
logs no such line.

## Discovery, Avahi and D-Bus

The image bundles `dbus` and `avahi-daemon` so that a plain
`docker compose up` is discoverable with no host setup. Whether they actually
start is decided once, at container start, and the container logs which branch
it took:

- the host's bus is bind-mounted in, as the `/var/run/dbus` directory or the
  `system_bus_socket` file alone — the bundled pair stays down and
  the player advertises through the host's Avahi. Use this when the host already
  runs Avahi, since `network_mode: host` would otherwise put two responders on
  port 5353;
- `SENDSPIN_SERVER` names a plain host or URL — the player dials out and the
  Sendspin spec suppresses the advertisement, so the bundled pair stays down.
  An `mdns:` prefixed value still needs mDNS to resolve the server, so there
  the pair does start;
- otherwise the bundled pair starts.

## State

`/data` holds the player's persistent state under `/data/state`: its keypair,
which is its identity, the servers it has paired with, and its volume, mute,
output delay and the last server it talked to. The Compose file keeps it in a
named volume, so a recreated container comes back as the same player, still
paired, at the same volume level. Losing the volume makes it a new, unpaired
player to every server.

## Bumping the player

`SENDSPIN_CLI_REF` and `SENDSPIN_CLI_SHA` at the top of the `Dockerfile` pin the
upstream ref and the commit it must resolve to. Change both together: the build
compares the clone's `HEAD` against `SENDSPIN_CLI_SHA` and aborts on a mismatch,
so a tag that has been repointed fails the build rather than silently shipping
different code.

The pin is one level deep. Upstream's CMake pulls in the `Sendspin/sendspin-cpp`
core by *tag*, not by commit, so that layer is pinned by upstream rather than
here. The tag in effect for a built image is recorded, along with both ARGs, in
`/usr/share/sendspin-cli/BUILD-INFO.txt`:

```sh
docker exec ma-local-audio cat /usr/share/sendspin-cli/BUILD-INFO.txt
```

`BUILD_FROM` selects the Home Assistant base image and defaults to the amd64
one. Both stages start from it, so the image is whatever architecture that
digest names: building for another one means building on that architecture and
passing the matching digest, which is what CI does per architecture. A plain
`docker build` with no build argument always produces an amd64 image.

## Home Assistant app

`local_audio/` is the app manifest, wrapping this same image, so the runtime
behaviour described above is shared. It reads its `name`, `log_level`, `input`,
`input_source`, `input_card_profile`, `server`, `buffer_ms`, `port`, `allow_unpaired`,
`local_pairing`, `local_pairing_port`, `hook_start` and `hook_stop` from the app
options instead of the environment.

The app's `input` is a dropdown rather than upstream's value. `test_tone` renders
as `input = tone`. `audio_panel` renders as `input = pulse`, which captures from
the `default-source` the Audio panel writes into `client.conf`. `named_source`
renders as `input = pulse:<input_source>`, a source or a sink, whose monitor is then
what is captured. The run script checks either one first: the sink this player plays
to, or a name PulseAudio does not list, leaves the player running with no input and
a line in the log naming what it can see, because the first would stream the
machine's own output back and the second would stop the player. `audio_panel` also
refuses any monitor, which can only be PulseAudio's fallback on a machine with no
input, since the panel offers none.

`input_card_profile`, `<card>:<profile>`, has no Compose equivalent. Before the input
check, the run script switches that card with `pactl set-card-profile`, never
sticky, and only to a profile that is listed, is not `available: no`, has an input,
and keeps the card's current `output:` side. PulseAudio itself accepts any profile,
including one that drops the sink. Anything else is a log line, and the player
starts either way.

For 5.1 or 7.1 playback, PulseAudio must expose six or eight channels on the selected output. If the card uses a stereo profile, select a surround profile in Advanced Mode under **Sound Cards & Splits**.

`local_pairing` is on by default there, and binds the endpoint to `172.30.32.1`,
the host's side of Home Assistant OS's `hassio` network: Music Assistant runs on
the same host, and nothing on the LAN can reach that address. A host without
that address leaves it off and says so in the log, and the token is then logged
at startup as before.

The two hooks are the one option here that is code rather than a value, and they
are the reason this app's AppArmor profile grants the player an exec at all. The
player runs a hook by exec'ing the shell, and its child profile in
`local_audio/apparmor.txt` permitted no exec of anything before that — so
without a rule the hooks would be configured, started, and fail — the log
would say the hook exited 127, which is a shell the player could not execute, and
nothing anywhere in the container would say that AppArmor was why. The rule is `/usr/bin/** ix`, which has to reach `/usr/bin/dash` because
that is where `/bin/sh` resolves to in this image and AppArmor mediates the
resolved path — a rule written against `/bin/sh` would load and then deny. It
covers the programs a hook runs as well as the shell, because a hook that could
run only the shell's builtins would not be a feature. `/usr/sbin` is deliberately
not granted beside it.

They are `ix` — the shell and everything it starts run under the player's own
profile — rather than a transition into a profile written for hooks, which would
be the better grant and cannot be expressed. A child profile is reachable only by
name; the one name form that needs none is `cx`, which resolves inside the
profile it is written in, and that profile is already a child. AppArmor allows
one level of child profile and no more: the second level loads and the transition
is then refused at exec with `profile transition not found`. Every other form
needs an absolute profile name, and this file may not use one because the
Supervisor rewrites the top-level name to the installed slug before loading.

What that costs, plainly: someone who takes this player over through the network
can now start a shell, and through it run any program in the image. What it does
not do is widen what any of them may touch — they all run under the same profile,
holding no capability, able to open only the files it lists. No file rule was added
alongside it: a hook writes where the player writes, or nowhere.

The other route to that shell is the one the feature is for, and it is worth being
equally plain about: anyone who can edit this app's options can run a command as
root inside a container with `host_network: true` and Home Assistant's audio mapped
in. That is not a privilege this change creates — someone with app-configuration
access on a Home Assistant machine can already install a terminal app and do more
than that — but it does mean the two fields deserve the same care as any other
root shell on the box.

The app uses Home Assistant's PulseAudio. Choose the Basic Mode output in the app's **Audio** panel or assign PulseAudio sinks to individual players in Advanced Mode. For direct hardware access to a DAC through `hw:` or `plughw:`, use Compose instead.

The app reaches Home Assistant's PulseAudio through the native `pulse` backend.
Up to 0.2.0 it went through ALSA's pulse plugin instead, which is what `default`
means under the `/etc/asound.conf` the Supervisor renders, and that plugin can
leave a poll pipe full with nothing to drain it and spin a core at 100% until
the app restarts
([#37](https://github.com/music-assistant/local-audio-addon/issues/37)). A bare
`pulse` names no sink, so libpulse plays to the *client* default exactly as it
did for the plugin's NULL device: the `default-sink` the Audio panel writes into
`client.conf`, which is also what the silent-output check below reads.

At startup the app logs the selected sink, its volume and its port. It warns about missing outputs or unavailable ports and suggests a `ha audio volume output` command for muted or silent sinks. This app-only check never changes the shared sink.

### When the output goes away mid-stream

Under Compose, the ALSA backend tries to reopen a lost output, such as an unplugged USB DAC, during playback. This applies to `default` and `hw:` PCMs, not to native `pulse` or `pipewire` outputs or the Home Assistant app.

The device going is reported once, with whatever ALSA called it:

```
alsa: 'default' is gone (No such device)
alsa: 'default' is not open -- discarding audio until it is back or a stream reconfigures it
```

Discarding rather than stalling is deliberate: the player is one of a
synchronized group, so it throws away its share of the audio and lets the rest
play on. Then it tries to reopen the device at the format the stream was
configured in, and each attempt says which way it went:

```
alsa: 'default' is not back -- trying again shortly
alsa: 'default' is back -- recovered without waiting for the next stream
```

The first of those is a debug line, so a default `log_level` shows only the
recovery. A new stream arriving mid-outage takes its own attempt first and logs
`alsa: could not restart 'default' (No such device) -- reopening` on its way
to one.

**The retries are bounded, and that is the part worth reading a log for.** Five
attempts per stream: the first about two seconds after the loss, each following
wait double the last up to a ceiling of thirty seconds — 2 + 4 + 8 + 16 + 30, so
roughly a minute of cover. That is longer than a sound server takes to come back
and longer than a DAC takes to be replugged, and it is deliberately not an
indefinite retry: an outage that outlives it was not going to be fixed by asking
again. When the budget is spent the player says so once, at warning level, and
stops asking until something reconfigures the device:

```
alsa: 'default' is not back -- discarding until the next stream
```

The next stream re-resolves the device name and opens it afresh, which is its
own recovery — so a log ending on that warning means the output never came back
inside the minute, not that the player stopped trying for good.

### Control socket

The player's control socket, `/run/sendspin-cli/socket/control.sock` in the
container, is reachable from outside it. The manifest maps this app's config
folder over `/run/sendspin-cli/socket` (`map`, type `app_config`, writable), so
`control.sock` sits in this app's folder on the host and another app that maps
`all_app_configs` can reach it — for example, a voice assistant that lowers the
volume while it talks. Only the socket directory is shared, which holds
`control.sock` and the player's `control.sock.lock`: the rendered
`sendspin-cli.conf` (mode `0600`), which can carry the credentials of a
`server`, stays in `/run/sendspin-cli` inside the container, and the pairing
token is never written to a file.

What is shared is the whole control channel. The socket answers `pair-token` and
`pair` as well as the volume commands, so every app that maps `all_app_configs`
can read the pairing token and confirm a pairing, where the token endpoint
itself is bound to the Supervisor's bridge alone. Read-only is no barrier, since
connecting to a socket is not a write to the folder.

The player creates the socket as root with mode `0600`, so only a program running
as root can open it: one running as any other user is refused, whatever it maps.
Under Compose the same holds for a container that shares the socket directory
through a volume, unless `SENDSPIN_USER_ID` gives the player, and with it the
socket, to another user.

### Running the player as a regular user

With `SENDSPIN_USER_ID` set (and optionally `SENDSPIN_USER_GROUP`), the container
still starts as root, and only the player is switched to that user. Its state in
`/data/state`, the control socket directory and the rendered configuration are
handed to the user at every start, so nothing has to be prepared on the host. The
control socket is then owned by that user, so a program running as the same user
can open it. Hooks run as that user too.

- The player gets the group `audio` and the groups that own the `/dev/snd` nodes.
- A sound server socket and cookie mounted from the host have to be readable by
  that user.
- The user needs no account in the image: it is given a passwd entry at start,
  which the bundled system bus asks for before it lets the player register over
  mDNS. With the host's system bus mounted, it is the host that has to know the
  user.
- A control socket directory on a volume can change hands: the socket and lock
  left by an earlier start are handed over with it.
- Unset again, the player runs as root and keeps the same state.

The Home Assistant app has no such setting.

## Cutting a release

The version is bumped by the pull request that makes the change, not at release
time: `local_audio/config.yaml` carries it and `local_audio/CHANGELOG.md` gains
its section as part of the work itself. Cutting a release is confirming that
those two say what is about to be published, and then tagging it.

A lightweight `vMAJOR.MINOR.PATCH` tag on a commit on `main` is the only thing
that publishes. `.github/workflows/release.yml` triggers on that and on nothing
else — no branch push, no pull request, no `workflow_dispatch` — so pushing the
tag is the decision, and there is no route to a published image that does not
go through it.

```sh
git tag v0.1.7 <the commit on main> && git push origin v0.1.7
```

The run opens with a preflight, ahead of the matrix so that a mistyped tag
fails in a minute rather than after two half-hour builds. It refuses a tag that
disagrees with the manifest's `version:` — the store card pulls `image:version`,
so a manifest naming a tag nobody pushed is an app that cannot install — and it
refuses anything that is not `vMAJOR.MINOR.PATCH`, which is how `v0.1.7rc1` is
turned away rather than published as `latest` with nobody having decided that
it should be.

Then one leg per architecture builds and pushes its image **by digest**, under
no tag at all, and pulls that digest back to smoke-test the bits that were
pushed rather than the ones that were built. Only with both legs green does the
manifest job tag `:VERSION` and `:latest`, both from one index so that `latest`
cannot come to mean something the version tag does not. A release that fails
halfway therefore leaves nothing installable behind — only unreferenced
digests, which no tag names and nothing will pull.

Last, and only once the manifest is published, the workflow writes the GitHub
Release. Its body is assembled from `local_audio/CHANGELOG.md` by
`scripts/release_notes.sh`: a line naming the image and the two tags it went out
under, then every `## X.Y.Z` section after the previous release's version
through this one. That range is what accounts for a skipped version — not every
bump is tagged, and 0.1.3 and 0.1.4 were bumped and then delivered by `v0.1.5` —
so the accounting is mechanical rather than a convention someone has to
remember, and a tag whose version has no changelog section fails the job instead
of publishing an empty body. A release wanting more than the sections say is
still edited by hand afterwards.

Attached to it is a `docker-compose.yml` pinned to the released image, which
`scripts/compose_pinned.sh` generates from the one in this repository by
replacing `build: .` with the image that was published. It is generated rather
than kept as a second copy so the two cannot drift, and it is never committed.

Once the whole workflow succeeds — the Release included —
`.github/workflows/sync-store.yml` mirrors `local_audio/` from the released
commit into the store repository and pushes it straight to the default branch
there; that is the second half of the flow, and **Store card sync** below covers
it. Nothing waits on a person, so the store offers the new version as soon as
the sync run finishes. A release job that failed after the image published does
hold the store bump back, because the sync only runs behind a release that
concluded green — re-running the workflow is what releases it.

`main`'s `version:` can therefore sit ahead of the newest tag. That is the design
rather than drift — the bump lands with the change and the tag is the separate
decision above — and it says only that the versions in between have not been
released yet.

## Store card sync

The card the store offers this app from lives in
[`music-assistant/home-assistant-addon`](https://github.com/music-assistant/home-assistant-addon),
and it names both the image and the version to pull, so it has to be bumped for
every release. `.github/workflows/sync-store.yml` does that: once a release has
published, it mirrors `local_audio/` from the released tag into that repository
and commits it straight onto the default branch there, as
`Update Local Audio to X.Y.Z` — which is how that repository's other cards are
bumped too. There is no pull request and nobody merges anything, so there is no
window in which ghcr carries a version the store does not offer. A push rejected
because that branch moved in the meantime is rebased and retried a few times;
one that failed for any other reason — an expired token, branch protection —
fails the job then and there with git's own output, rather than being retried as
a race and reported as one.

It mirrors the whole directory rather than the version line, so a release that
changed the app's README, translations or apparmor profile carries those across
too. Wholesale in both directions: an edit made to `local_audio/` on the store
side is reverted by the next release, with no review in front of it. The card's
`icon.png` and `logo.png` are the exception, held as store-owned and left alone
— and if this repository ever starts shipping either, the sync stops and says so
rather than deciding on its own which copy wins. Anything else the store means
to keep belongs on that list in the workflow.

The sync reads a `STORE_SYNC_TOKEN` secret from this repository: a fine-grained
token scoped to `music-assistant/home-assistant-addon` alone, granting
`contents: write` and nothing else. Creating it is a manual step, and until it
exists every release fails its sync and says so. The commits it pushes are
authored by `github-actions[bot]` but made over that token, so a machine account
keeps the store's history legible if a personal one reads oddly there. A sync
that failed quietly would have no symptom at all: the store would go on offering
the previous version, every install would keep working, and the release would
simply never arrive.

## Health

The image's `HEALTHCHECK` asks the player over its control socket, and, when the
bundled daemons are running, checks that `avahi-daemon` is alive too — a player
that cannot advertise is undiscoverable, which should be visible rather than
look like an idle instance. To query it by hand:

```sh
docker exec ma-local-audio sendspin-cli status \
    --control-socket /run/sendspin-cli/socket/control.sock
```

The Home Assistant Supervisor ignores `HEALTHCHECK`, so this is for the Compose
audience.

A player that exits with an error stops the whole container rather than being
restarted in place: the config is rendered from the environment or the app
options, so nothing can change between attempts, and a stopped container is
visible where an internal crash loop is not. Compose's `restart: unless-stopped`
is the retry policy.

## Licence

Apache-2.0, see [LICENSE](LICENSE). `sendspin-cli` is Apache-2.0 upstream.
