# The player lives upstream and is built here from a pinned ref; this repo never
# forks it. Bump both ARGs together: the SHA is checked against the clone, so a
# repointed tag fails the build instead of quietly shipping different code.
# The SHA is the commit the tag points at, not the annotated tag object.
ARG SENDSPIN_CLI_REF=v1.1.0
ARG SENDSPIN_CLI_SHA=5fbe4acfd1b46e6ddab6ed149fa2b2f563fcd1c6

# ghcr.io/home-assistant/amd64-base-debian:trixie, which ships s6-overlay v3 and
# bashio. CI overrides this with the digest for the architecture it is building;
# those per-arch digests live in .github/workflows/build.yml and release.yml, and
# a bump must move all three files together.
#
# All stages start from it, so each binary is linked against the libc it runs on
# and a build pulls nothing from Docker Hub. The digest is per-architecture, not
# a multi-arch index: the image is whatever architecture BUILD_FROM names, so
# build natively and pass the matching digest rather than cross-building.
ARG BUILD_FROM=ghcr.io/home-assistant/amd64-base-debian@sha256:9281ee991c28532ddae10114ac84750f4aca287a496f6e19583f3a750ad5e786

# s6-overlay and bashio come along unused: only /stage and /build-info.txt
# leave this stage.
FROM ${BUILD_FROM} AS build

SHELL ["/bin/bash", "-o", "pipefail", "-c"]

ARG SENDSPIN_CLI_REF
ARG SENDSPIN_CLI_SHA

# PortAudio is deliberately absent: the route it takes to a Linux sound card is
# ALSA, which this image already has, so it would be a second way to reach the
# same devices. libpulse-dev and libpipewire-0.3-dev build the two native
# sound-server backends, which reach the same servers ALSA's plugin PCMs do but
# not through a plugin -- see the runtime stage below for what that buys and
# what it costs.
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        build-essential \
        ca-certificates \
        cmake \
        git \
        libasound2-dev \
        libavahi-compat-libdnssd-dev \
        libpipewire-0.3-dev \
        libpulse-dev \
        pkg-config \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src

RUN git clone --depth 1 --branch "${SENDSPIN_CLI_REF}" \
        https://github.com/Sendspin/sendspin-cpp-cli.git . \
    && cloned="$(git rev-parse --verify HEAD)" \
    && if [ "${cloned}" != "${SENDSPIN_CLI_SHA}" ]; then \
        echo "sendspin-cli ${SENDSPIN_CLI_REF} is ${cloned}, expected ${SENDSPIN_CLI_SHA}" >&2; \
        exit 1; \
    fi

# The flags state intent and the greps enforce it; neither does the other's job.
# Upstream auto-detects every backend, so a flag left off would make this image's
# shape a property of whatever the build host had installed -- but asking is not
# getting, and `=ON` is only a request: a missing -dev dependency does not fail
# the configure step, it drops the backend and carries on. The greps are what
# turns that into a failed build. They are the only guard in this stage;
# scripts/smoke_test.sh asserts the same five off the binary that shipped.
#
# The TUI is upstream's FTXUI `tui` subcommand, for a person at a terminal; this
# image is headless. Its configure prints no status line to grep, so the smoke
# test asserts its absence off the binary instead.
RUN cmake -B build \
        -DCMAKE_BUILD_TYPE=Release \
        -DSENDSPIN_CLI_WITH_MDNS=ON \
        -DSENDSPIN_CLI_WITH_PORTAUDIO=OFF \
        -DSENDSPIN_CLI_WITH_PULSE=ON \
        -DSENDSPIN_CLI_WITH_PIPEWIRE=ON \
        -DSENDSPIN_CLI_WITH_TUI=OFF \
        -DSENDSPIN_CLI_BUILD_TESTS=OFF \
        | tee configure.log \
    && grep -qE '^-- sendspin-cli audio backends: null, stdout, alsa, pulse, pipewire$' configure.log \
    && grep -qE '^-- sendspin-cli mDNS: dns_sd \(.*libdns_sd\.so.*\)$' configure.log

RUN cmake --build build -j"$(nproc)"

RUN DESTDIR=/stage cmake --install build --component sendspin-cli --strip

# SENDSPIN_GIT_TAG is the Sendspin/sendspin-cpp tag upstream's CMake pulls in via
# FetchContent, so it is the transitive pin this image inherits.
RUN core_tag="$(sed -n 's/^set(SENDSPIN_GIT_TAG "\([^"]*\)".*/\1/p' CMakeLists.txt)" \
    && test -n "${core_tag}" \
    && printf 'SENDSPIN_CLI_REF=%s\nSENDSPIN_CLI_SHA=%s\nSENDSPIN_GIT_TAG=%s\n' \
        "${SENDSPIN_CLI_REF}" "${SENDSPIN_CLI_SHA}" "${core_tag}" \
        > /build-info.txt


FROM ${BUILD_FROM} AS ui-build
RUN apt-get update \
    && apt-get install -y --no-install-recommends nodejs npm \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /web
COPY web/package*.json ./
RUN npm ci
COPY web/ ./
RUN npm run build

FROM ${BUILD_FROM} AS manager-build
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        build-essential cmake libboost-dev libpulse-dev libssl-dev pkg-config \
        libftdi1-dev libusb-1.0-0-dev libhidapi-dev libcurl4-openssl-dev \
        libyaml-cpp-dev nlohmann-json3-dev zlib1g-dev libmosquitto-dev \
    && rm -rf /var/lib/apt/lists/*
COPY manager/ /manager/
COPY --from=ui-build /web/dist /web-dist
RUN cmake -S /manager -B /build -DCMAKE_BUILD_TYPE=Release -DLOCAL_AUDIO_WEB_DIR=/web-dist \
    && cmake --build /build -j2 \
    && cmake --install /build --prefix /usr --strip

FROM ${BUILD_FROM}

ARG SENDSPIN_CLI_REF

LABEL \
    org.opencontainers.image.source="https://github.com/music-assistant/local-audio-addon" \
    org.opencontainers.image.version="${SENDSPIN_CLI_REF}" \
    org.opencontainers.image.licenses="Apache-2.0"

# Only standalone bundled mode starts pulseaudio. Home Assistant still uses
# its own server through the native `pulse` backend, not ALSA's pulse plugin.
# Remove Debian's server-package overrides so installing the daemon neither
# redirects ALSA's default PCM nor enables per-user daemon autospawn.
#
# pulseaudio-utils brings both `pactl` (which sendspin-init uses to read the
# selected sink's level and warn if it is silent, without needing a Supervisor
# permission for /audio) and libpulse0 for the native `pulse` backend.
#
# What the two native backends buy over reaching the same servers through ALSA's
# `pulse` and `pipewire` plugin PCMs, which is the route that was already here:
# `-l` can enumerate the server's sinks and nodes, so `-o` can name one where
# the plugin route needs PULSE_SINK or an .asoundrc; the host's mixer sees a
# stream called sendspin-cli rather than one more "ALSA plug-in"; and the
# playout timing is the server's own. That last one is why this is not cosmetic
# for this player: through the plugin, snd_pcm_delay() reports the plugin's
# buffering rather than the server's, and a synchronised multi-room player is
# exactly the thing that cannot afford a sync figure about the wrong buffer.
#
# The native PulseAudio backend costs nothing at runtime -- libpulse0 is already
# here, brought in by pulseaudio-utils above. libpipewire-0.3-0t64 is the whole price of the PipeWire
# one, and it is not small: it hard-depends on libspa-0.2-modules of the same
# version, whose own dependencies bring an LV2 host and a resampler with it.
# Twelve packages in all -- libpipewire-0.3-0t64 and libspa-0.2-modules
# themselves, then libabsl20240722, libebur128-1, libfftw3-single3, liblilv-0-0,
# libmysofa1, libserd-0-0, libsord-0-0, libsratom-0-0, libwebrtc-audio-processing-1-3
# and libzix-0-0 -- for about 16.6 MB, measured as the difference over the set
# above on debian:trixie-slim. libsndfile1 is a dependency of that set too and
# is absent from this list only because pulseaudio-utils already brought it.
#
# Upstream is clear that PipeWire reaches no host libpulse cannot, since
# pipewire-pulse is on every PipeWire desktop. What it buys is node selection --
# pipewire-pulse presents sinks, a compatibility view of the graph rather than
# the graph -- and no compatibility layer in the audio path at all. The hosts it
# adds outright are the narrow case: a machine running PipeWire with no
# pipewire-pulse installed, where a libpulse client finds nothing to connect to.
#
# Note the t64 suffix: there is no plain libpipewire-0.3-0 in trixie. Trixie
# ships PipeWire 1.4.2, well past the 0.3.64 upstream requires for the node
# targeting that makes `-o pipewire:<node>` name a node rather than be ignored.
RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        avahi-daemon \
        dbus \
        libasound2t64 \
        libftdi1-2 libhidapi-hidraw0 libcurl4t64 ca-certificates libmosquitto1 \
        libavahi-compat-libdnssd1 \
        libpipewire-0.3-0t64 \
        libssl3t64 \
        libstdc++6 \
        libyaml-cpp0.8 \
        pulseaudio \
        pulseaudio-utils \
    && rm -f /etc/alsa/conf.d/99-pulse.conf /etc/pulse/client.conf.d/01-enable-autospawn.conf /etc/pulse/default.pa \
    && rm -rf /var/lib/apt/lists/*

# The base image sets this too, but the s6-overlay default is to carry on: the
# sendspin-init oneshot reports a Supervisor it cannot reach by failing, and
# that has to stop the container rather than leave the services to flounder.
ENV S6_BEHAVIOUR_IF_STAGE2_FAILS=2

# The Supervisor stops an add-on with the grace its `timeout` option asks for and
# calls a container that overruns it a failure. That option defaults to 10s and
# config.yaml does not set it, so the shutdown needs a budget it cannot exceed.
# Raising `timeout` instead would buy silence rather than a clean stop, and the
# add-on would still be sitting there not shutting down.
#
# PulseAudio stops alongside Avahi, so the longest chain is still three
# longruns in sequence, each bounded by its own
# `timeout-kill` of 2000ms, and this is what bounds the tail after them: 3 * 2000
# + 2000 = 8s worst case, measured at 8.2s with all three deliberately wedged.
#
# The other two gracetimes s6-overlay documents are deliberately absent. They
# look relevant and are not: S6_SERVICES_GRACETIME only bounds the v2-style
# services under /etc/services.d, and S6_KILL_FINISH_MAXTIME only bounds
# /etc/cont-finish.d scripts. This image ships neither directory.
ENV S6_KILL_GRACETIME=2000

COPY --from=build /stage/usr/local/bin/sendspin-cli /usr/bin/sendspin-cli
COPY --from=build /build-info.txt /usr/share/sendspin-cli/BUILD-INFO.txt
COPY --from=manager-build /usr/bin/local-audio-manager /usr/bin/local-audio-manager
COPY rootfs/ /

# No ENTRYPOINT or CMD: the base image's /init runs s6, which starts the
# services in rootfs/etc/s6-overlay.
HEALTHCHECK --interval=30s --timeout=10s --start-period=30s --retries=3 \
    CMD ["/usr/bin/container-healthcheck"]
