#!/usr/bin/env bash
#
# Boot-level checks for a built local-audio image: that it comes up, renders the configuration
# its options asked for, runs its bundled daemons only where they serve a purpose, keeps
# credentials out of what it logs, and fails loudly rather than quietly. The `check_*` functions
# below carry the detail.
#
# The suite runs once per option source, because where the options come from is the riskiest
# logic in the image. `--mode standalone` delivers them as SENDSPIN_* environment variables,
# which is what a Compose user does; `--mode addon` serves them from a stand-in Supervisor over
# the API bashio reads, which is what the add-on does. Every check below is written once and both
# modes deliver to it, so the two paths cannot end up held to different standards.
#
# Needs: docker, and python3 for the two stand-ins it runs on the host -- a Supervisor in add-on
# mode, and a Music Assistant server for the checks that need a stream to have happened. The
# server is aiosendspin, so the python3 that runs it needs scripts/smoke_requirements.txt
# installed; point SMOKE_PYTHON at a virtualenv's interpreter that has them, or leave it to the
# python3 on PATH. Two checks confine a container with the add-on's own AppArmor profile, and need
# a kernel that enforces one plus apparmor_parser and the privilege to load it; without those they
# say so and are skipped, unless --require-apparmor is given, which makes that a failure instead.
#
# Usage: scripts/smoke_test.sh <image-ref> [--mode standalone|addon] [--require-apparmor]

set -euo pipefail

MODE=standalone
IMAGE=''
REQUIRE_APPARMOR=false

usage() {
    printf 'usage: %s <image-ref> [--mode standalone|addon] [--require-apparmor]\n' "$0" >&2
}

while [ "$#" -gt 0 ]; do
    case $1 in
        --mode)
            # A bare trailing --mode must refuse with the usage line: without
            # this, `MODE=$2` trips `set -u` and the script dies on an unbound
            # variable having printed nothing that says what was wrong.
            [ "$#" -ge 2 ] || {
                usage
                exit 2
            }
            MODE=$2
            shift 2
            ;;
        --require-apparmor)
            REQUIRE_APPARMOR=true
            shift
            ;;
        -h | --help)
            usage
            exit 0
            ;;
        -*)
            usage
            exit 2
            ;;
        *)
            IMAGE=$1
            shift
            ;;
    esac
done

if [ -z "$IMAGE" ]; then
    usage
    exit 2
fi

case $MODE in
    standalone | addon) ;;
    *)
        usage
        exit 2
        ;;
esac

readonly MODE IMAGE REQUIRE_APPARMOR

SCRIPT_DIR="$(cd -- "$(dirname -- "$0")" && pwd)"
readonly SCRIPT_DIR
readonly FAKE_SUPERVISOR="$SCRIPT_DIR/fake_supervisor.py"
readonly FAKE_SERVER="$SCRIPT_DIR/fake_server.py"
readonly FAKE_PACTL="$SCRIPT_DIR/fake_pactl.sh"
readonly SMOKE_PYTHON="${SMOKE_PYTHON:-python3}"

# The add-on's own AppArmor profile. The name it is loaded under is APPARMOR_SLUG, below.
readonly APPARMOR_SOURCE="$SCRIPT_DIR/../local_audio/apparmor.txt"

# The option values the checks ask for. A space in the name is deliberate: it is the one option
# whose value reaches both the config file and the mDNS advertisement, and quoting it wrongly is
# the mistake that would show up there. `debug` rather than the default, so that the config
# asserted below proves the level was delivered rather than defaulted.
readonly PLAYER_NAME='Smoke Test Player'
readonly PLAYER_LOG_LEVEL=debug

# TEST-NET-1 (RFC 5737), so a dial-out player has somewhere to aim that no real host answers.
readonly UNREACHABLE_SERVER=192.0.2.1:8927
readonly CREDENTIALLED_SERVER='ws://user:s3cr3t@192.0.2.1:8927/sendspin'
readonly CREDENTIAL=s3cr3t

# Only the add-on path uses this. It is what the Supervisor injects, what the image keys the
# add-on branch off, and what the stand-in refuses a request without -- so a token the container
# failed to forward fails the run rather than passing unnoticed.
readonly SUPERVISOR_TOKEN=smoke-supervisor-token
readonly INGRESS_PORT=18173

# What the stream-hook checks ask a hook to print, and it is written the way it is on purpose.
#
# `%s` fed from the event, so the start and stop hooks print different lines. Asserting both is
# then a statement that each one fired on its own event rather than one of them firing twice,
# and it is the only thing in this suite that reads the environment a hook is handed.
#
# /usr/bin/printf rather than printf, because printf is one of dash's builtins -- so the bare
# name would prove the shell started and nothing about whether the shell can then run a
# program. The absolute path is a second exec, from inside the hook, which is what an amplifier
# relay's `curl` would need and what the profile's one exec rule has to cover as well.
# shellcheck disable=SC2016  # $SENDSPIN_EVENT is for the hook's shell, not for this one.
readonly HOOK_COMMAND='/usr/bin/printf "the %s hook ran\n" "$SENDSPIN_EVENT"'

# The alias a player reaches the stand-in server on, resolved to the host with --add-host. The
# stand-in binds a port the OS picks, which lands in SERVER_PORT when it starts.
readonly SERVER_HOST=sendspin-server

# `supervisor` is the host the real Supervisor answers on, and the one bashio's default URL
# names. Only the port is test-specific -- the stand-in cannot have 80 on the runner -- so
# SUPERVISOR_API is set to carry it, and bashio's default port is the one thing this cannot
# cover. The image hard-codes neither, so there is nothing left there for it to get wrong.
readonly SUPERVISOR_HOST=supervisor

# Sized for a loaded shared CI runner rather than a laptop: being generous costs nothing unless
# something is already wrong, and every wait returns as soon as its condition holds. The health
# timeout is long because it is waiting on Docker's own schedule: the HEALTHCHECK has a 30s start
# period and a 30s interval.
readonly BOOT_TIMEOUT_S=60
readonly EXIT_TIMEOUT_S=60
readonly HEALTH_TIMEOUT_S=150

# The one deadline that is not ours to choose. It is handed to `docker stop`, so it is the grace
# period the s6 shutdown is held to rather than a deadline on a poll. 10 is the Supervisor's own
# add-on `timeout` option, which defaults to 10 and which local_audio/config.yaml does not set.
# Anything more generous here passes a shutdown that real Home Assistant kills, which is exactly
# how the 137 on every stop went unnoticed.
readonly STOP_TIMEOUT_S=10

# What the shutdown is held to, as against the grace above it, and not a number chosen here: it
# is the worst case the image computes for itself in the Dockerfile's S6_KILL_GRACETIME comment
# -- three longruns at 2000ms of `timeout-kill` each, plus the 2000ms tail. Every service can
# wedge and still come in under it.
#
# So a stop that exceeds this is one whose bounds are not holding, whatever the grace period
# happens to allow. This is the one deadline here that is deliberately tight where the waits
# above are deliberately generous, and the difference is what each bounds: those bound a loaded
# runner, this bounds the image, and the image's own arithmetic does not slow down under load. A
# healthy stop measures two to three seconds.
#
# `SECONDS` counts whole seconds and rounds down, so what this refuses in practice is nine and
# over. A red here is a shutdown that has lost its bound; raising the number would only hide the
# next one.
readonly STOP_BUDGET_S=8

WORK_DIR="$(mktemp -d)"
readonly HOST_BUS_DIR="$WORK_DIR/bus"
readonly FAKE_PULSE_DIR="$WORK_DIR/pulse"
readonly WORK_DIR

# Every container this run creates is named from this, so a run that died without sweeping up
# leaves nothing a later one can collide with.
readonly RUN_PREFIX="sendspin-smoke-$$"

# A loaded profile is machine state rather than this run's own, and the two modes run one after
# the other on the same host. Unique for the same reason RUN_PREFIX is: without it a second run
# replaces and then unloads the profile the first is still confining a container with. The shape
# is the Supervisor's -- a prefix, then the add-on slug.
readonly APPARMOR_SLUG="smoke$$_local_audio"

CONTAINERS=()
PLAYER=''
APPARMOR_LOADED=''
APPARMOR_SUDO=()
APPARMOR_UNAVAILABLE=''
SUPERVISOR_PID=''
SUPERVISOR_PORT=''
SUPERVISOR_MARKER=''
SERVER_PID=''
SERVER_PORT=''
SERVER_MARKER=''
SERVER_TOKEN_FILE=''
LAST_RUN_ARGS=()
VOLUMES=()
CHECKS=0

fail() {
    printf 'smoke: FAIL: %s\n' "$*" >&2
    exit 1
}

pass() {
    printf 'smoke: ok -- %s\n' "$*"
}

# For a check the runner cannot host, as against one that failed. `--require-apparmor` turns it
# into a refusal, which CI passes, so that nowhere able to run a check reports green without
# having run it. Counted either way and reported at the end, so a developer on a laptop is told
# what went uncovered rather than left to read a partial run as a full pass.
SKIPPED=0

skip() {
    if [ "$REQUIRE_APPARMOR" = true ]; then
        fail "$* (refused rather than skipped, because --require-apparmor was given)"
    fi
    SKIPPED=$((SKIPPED + 1))
    printf 'smoke: SKIP -- %s\n' "$*" >&2
}

step() {
    CHECKS=$((CHECKS + 1))
    printf '\nsmoke: %s (%s mode)\n' "$1" "$MODE"
}

stop_supervisor() {
    if [ -n "$SUPERVISOR_PID" ]; then
        kill "$SUPERVISOR_PID" 2>/dev/null || true
        wait "$SUPERVISOR_PID" 2>/dev/null || true
    fi
    SUPERVISOR_PID=''
    SUPERVISOR_PORT=''
}

stop_server() {
    if [ -n "$SERVER_PID" ]; then
        kill "$SERVER_PID" 2>/dev/null || true
        wait "$SERVER_PID" 2>/dev/null || true
    fi
    SERVER_PID=''
    SERVER_PORT=''
    SERVER_MARKER=''
    SERVER_TOKEN_FILE=''
}

cleanup() {
    local container
    stop_supervisor
    stop_server
    local volume
    for container in ${CONTAINERS[@]+"${CONTAINERS[@]}"}; do
        docker rm --force --volumes "$container" >/dev/null 2>&1 || true
    done
    for volume in ${VOLUMES[@]+"${VOLUMES[@]}"}; do
        docker volume rm --force "$volume" >/dev/null 2>&1 || true
    done
    # After the containers, so nothing is still running under the profile as it is unloaded. The
    # kernel keeps it otherwise, and a later run would confine against whatever this one left. A
    # no-op where the check unloaded it itself, which is the ordinary path.
    unload_apparmor_profile
    rm -rf "$WORK_DIR"
}
trap cleanup EXIT

# ==============================================================================
# Reading a container
# ==============================================================================
#
# Nothing here pipes `docker logs` into grep: `grep -q` exits at its first match, `docker logs`
# then dies of SIGPIPE, and under `set -o pipefail` the shell reads a *successful* match as a
# failed pipeline. Every assertion below therefore dumps the logs to a file first and greps the
# file.

# Writes a container's combined output to a file and echoes the path. Not an error if the
# container has already exited -- that is the subject of three of the checks.
logs_of() {
    local container=$1
    local path="$WORK_DIR/${container}.log"
    docker logs "$container" >"$path" 2>&1 || true
    printf '%s\n' "$path"
}

# Prints what a container said, labelled, for a failure message. The logs are the only evidence
# a CI run leaves behind.
show_logs() {
    local container=$1
    printf '\n---- %s ----\n' "$container" >&2
    cat "$(logs_of "$container")" >&2
    printf -- '---- end %s ----\n' "$container" >&2
    # Only ever on the way to a failure. A denial is what a confined container fails on and the
    # container's own log never mentions it, so a red CI run has to carry it out or the evidence
    # is gone with the runner. Asserting on it instead would be a check that passes on an empty
    # buffer, which the kernel is free to hand back.
    if [ -n "$APPARMOR_LOADED" ]; then
        printf -- '---- recent AppArmor denials ----\n' >&2
        ${APPARMOR_SUDO[@]+"${APPARMOR_SUDO[@]}"} dmesg 2>/dev/null |
            grep -F 'apparmor="DENIED"' | tail -20 >&2 || true
        printf -- '---- end AppArmor denials ----\n' >&2
    fi
    if [ -n "$SUPERVISOR_PID" ]; then
        printf -- '---- stand-in Supervisor ----\n' >&2
        cat "$WORK_DIR/supervisor.log" >&2
        printf -- '---- end stand-in Supervisor ----\n' >&2
    fi
    if [ -n "$SERVER_PID" ]; then
        printf -- '---- stand-in server ----\n' >&2
        cat "$WORK_DIR/server.log" >&2
        printf -- '---- end stand-in server ----\n' >&2
    fi
}

# Waits until `text` -- a fixed string, not a pattern -- appears in a container's output, or
# `limit` seconds pass.
wait_for_log() {
    local container=$1 text=$2 limit=$3
    local waited=0
    while [ "$waited" -lt "$((limit * 10))" ]; do
        if grep -F -e "$text" "$(logs_of "$container")" >/dev/null; then
            return 0
        fi
        sleep 0.1
        waited=$((waited + 1))
    done
    return 1
}

assert_log() {
    local container=$1 text=$2 what=$3
    if ! wait_for_log "$container" "$text" "$BOOT_TIMEOUT_S"; then
        show_logs "$container"
        fail "$what -- no '$text' in the container log"
    fi
    pass "$what"
}

# The mirror of assert_log, for lines that must not appear. What the caller waited for before
# calling this is what makes the absence mean anything: nothing here can prove a line will never
# arrive, only that it has not yet.
refute_log() {
    local container=$1 text=$2 what=$3
    if grep -F -e "$text" "$(logs_of "$container")" >/dev/null; then
        show_logs "$container"
        fail "$what -- '$text' is in the container log and should not be"
    fi
    pass "$what"
}

wait_for_exit() {
    local container=$1 limit=$2
    local waited=0
    while [ "$waited" -lt "$((limit * 10))" ]; do
        if [ "$(docker inspect --format '{{.State.Running}}' "$container")" = false ]; then
            return 0
        fi
        sleep 0.1
        waited=$((waited + 1))
    done
    return 1
}

assert_exit_code() {
    local container=$1 expected=$2 what=$3
    local code
    code=$(docker inspect --format '{{.State.ExitCode}}' "$container")
    if [ "$code" != "$expected" ]; then
        show_logs "$container"
        fail "$what -- the container exited $code, not $expected"
    fi
    pass "$what"
}

# Writes the rendered player configuration to a file and echoes the path. `docker cp` rather
# than `docker exec cat`, because some of what is worth asserting about a rendered config is on
# a container the player has since halted, and exec needs one that is still up. Docker's own
# error is carried into the failure: a cp that failed because the container was removed is a
# different fault from one that found no file, and collapsing the two sends a reader looking in
# the wrong place.
config_of() {
    local container=$1
    local path="$WORK_DIR/${container}.conf"
    local err
    err=$(docker cp "$container:/run/sendspin-cli/sendspin-cli.conf" "$path" 2>&1) ||
        fail "could not read /run/sendspin-cli/sendspin-cli.conf out of the container -- $err"
    printf '%s\n' "$path"
}

assert_config_line() {
    local container=$1 pattern=$2 what=$3
    local path
    path=$(config_of "$container")
    if ! grep -E -e "$pattern" "$path" >/dev/null; then
        printf '\n---- rendered config ----\n' >&2
        cat "$path" >&2
        fail "$what -- no line matching /$pattern/ in the rendered config"
    fi
    pass "$what"
}

refute_config_line() {
    local container=$1 pattern=$2 what=$3
    local path
    path=$(config_of "$container")
    if grep -E -e "$pattern" "$path" >/dev/null; then
        printf '\n---- rendered config ----\n' >&2
        cat "$path" >&2
        fail "$what -- a line matching /$pattern/ is in the rendered config and should not be"
    fi
    pass "$what"
}

# `docker top` runs on the host, so it cannot be defeated by an image that ships no `ps` -- this
# one does not -- and is not something a broken container can answer wrongly. Matching is on the
# daemon binaries' own names, which neither `s6-supervise avahi` nor the `s6-pause` standing in
# for a service left down contains.
processes_of() {
    local container=$1
    local path="$WORK_DIR/${container}.procs"
    docker top "$container" >"$path" || fail 'could not read the container process list'
    printf '%s\n' "$path"
}

assert_process() {
    local container=$1 name=$2 what=$3
    local path
    path=$(processes_of "$container")
    if ! grep -F -e "$name" "$path" >/dev/null; then
        printf '\n---- container processes ----\n' >&2
        cat "$path" >&2
        fail "$what -- '$name' is not running"
    fi
    pass "$what"
}

refute_process() {
    local container=$1 name=$2 what=$3
    local path
    path=$(processes_of "$container")
    if grep -F -e "$name" "$path" >/dev/null; then
        printf '\n---- container processes ----\n' >&2
        cat "$path" >&2
        fail "$what -- '$name' is running and should not be"
    fi
    pass "$what"
}

# ==============================================================================
# The stand-in Supervisor
# ==============================================================================

# Starts the stand-in on a port the OS picks, serving the options given as `key=value` pairs. The
# stand-in leaves an empty value out, the way the Supervisor leaves out an option nobody set.
#
# Pairs rather than positional parameters so that a new option is one more argument at the call
# site instead of a signature every caller has to be walked through in step.
start_supervisor() {
    local pair
    local log="$WORK_DIR/supervisor.log"
    local waited=0
    local -a options

    for pair in "$@"; do
        options+=(--option "$pair")
    done

    stop_supervisor
    SUPERVISOR_MARKER="$WORK_DIR/supervisor-requests-${CHECKS}"
    : >"$log"

    python3 "$FAKE_SUPERVISOR" \
        --token "$SUPERVISOR_TOKEN" \
        --ingress-port "$INGRESS_PORT" \
        --marker "$SUPERVISOR_MARKER" \
        ${options[@]+"${options[@]}"} \
        >"$log" 2>&1 &
    SUPERVISOR_PID=$!

    # Waited for rather than assumed: bashio's fetch does not retry, and the oneshot that makes
    # it is on a 30s timeout, so a stand-in still binding its port when the player asks would
    # fail the run for the wrong reason.
    while [ "$waited" -lt "$((BOOT_TIMEOUT_S * 10))" ]; do
        if grep -F -e 'listening on port ' "$log" >/dev/null 2>&1; then
            SUPERVISOR_PORT=$(sed -n 's/.*listening on port \([0-9]*\).*/\1/p' "$log" | head -1)
            [ -n "$SUPERVISOR_PORT" ] || fail 'the stand-in Supervisor printed no port'
            return 0
        fi
        if ! kill -0 "$SUPERVISOR_PID" 2>/dev/null; then
            cat "$log" >&2
            fail 'the stand-in Supervisor died before it was listening'
        fi
        sleep 0.1
        waited=$((waited + 1))
    done

    cat "$log" >&2
    fail 'the stand-in Supervisor never reported a port'
}

# Every request the stand-in answered since it was started, one outcome per line. `ok <header>
# <method> <path>` is an authenticated request to a route it serves; anything else is a request
# that should not have happened.
assert_supervisor_requests() {
    local what=$1
    local unexpected

    [ -s "$SUPERVISOR_MARKER" ] || fail "$what -- the stand-in Supervisor was never asked"
    unexpected=$(grep -c -v -e '^ok ' "$SUPERVISOR_MARKER" || true)
    if [ "$unexpected" != 0 ]; then
        cat "$SUPERVISOR_MARKER" >&2
        fail "$what -- $unexpected request(s) arrived unauthenticated or off-route"
    fi
    grep -q ' GET /addons/self/options/config$' "$SUPERVISOR_MARKER" || fail 'options not fetched'
    grep -q ' GET /addons/self/info$' "$SUPERVISOR_MARKER" || fail 'ingress port not fetched'
    pass "$what: $(head -1 "$SUPERVISOR_MARKER")"
}

# ==============================================================================
# The stand-in Music Assistant server
# ==============================================================================
#
# Only the stream-hook checks need one. Every other check here is about a player that has been
# started and configured, which needs no server at all -- and the two connection-mode checks
# deliberately aim at an address nothing answers on.

# Starts the stand-in on a port the OS picks and leaves it in SERVER_PORT. The player is pointed
# at it by `server=$SERVER_HOST:$SERVER_PORT`, which start_player turns into an --add-host.
start_server() {
    local log="$WORK_DIR/server.log"
    local waited=0

    stop_server
    SERVER_MARKER="$WORK_DIR/server-connections-${CHECKS}"
    SERVER_TOKEN_FILE="$WORK_DIR/server-token-${CHECKS}"
    : >"$log"

    "$SMOKE_PYTHON" "$FAKE_SERVER" --marker "$SERVER_MARKER" --token-file "$SERVER_TOKEN_FILE" \
        >"$log" 2>&1 &
    SERVER_PID=$!

    while [ "$waited" -lt "$((BOOT_TIMEOUT_S * 10))" ]; do
        if grep -F -e 'listening on port ' "$log" >/dev/null 2>&1; then
            SERVER_PORT=$(sed -n 's/.*listening on port \([0-9]*\).*/\1/p' "$log" | head -1)
            [ -n "$SERVER_PORT" ] || fail 'the stand-in server printed no port'
            return 0
        fi
        if ! kill -0 "$SERVER_PID" 2>/dev/null; then
            cat "$log" >&2
            fail 'the stand-in server died before it was listening'
        fi
        sleep 0.1
        waited=$((waited + 1))
    done

    cat "$log" >&2
    fail 'the stand-in server never reported a port'
}

# That the stand-in got as far as `outcome` with the player under test. It is what keeps the
# hook assertions honest about which half failed: without it, a player that never reached the
# stand-in at all -- a container with no route to the host, a stream that was refused -- reads
# as a hook that did not run, and the failure names the wrong thing.
assert_server_reached() {
    local outcome=$1 what=$2
    local waited=0

    [ -n "$SERVER_MARKER" ] || fail "$what -- no stand-in server was started for this check"
    while [ "$waited" -lt "$((BOOT_TIMEOUT_S * 10))" ]; do
        if grep -F -x -e "$outcome" "$SERVER_MARKER" >/dev/null 2>&1; then
            pass "$what"
            return 0
        fi
        sleep 0.1
        waited=$((waited + 1))
    done

    printf '\n---- stand-in server ----\n' >&2
    cat "$WORK_DIR/server.log" >&2
    printf -- '---- end stand-in server ----\n' >&2
    fail "$what -- the stand-in server never recorded '$outcome'"
}

# ==============================================================================
# The player's identity and pairing token
# ==============================================================================

# The token as `sendspin-cli pair-token` hands it over, polled until the control socket answers.
# Kept in a variable by the caller and never printed: a failure message that echoed it would be
# the leak the checks below are about.
pairing_token_of() {
    local container=$1
    local waited=0 token
    while [ "$waited" -lt "$((BOOT_TIMEOUT_S * 10))" ]; do
        if token=$(docker exec "$container" \
            sendspin-cli pair-token --control-socket /run/sendspin-cli/socket/control.sock 2>/dev/null); then
            printf '%s\n' "$token"
            return 0
        fi
        sleep 0.1
        waited=$((waited + 1))
    done
    show_logs "$container"
    fail 'sendspin-cli pair-token never answered'
}

client_id_of() {
    local container=$1
    local waited=0 out
    while [ "$waited" -lt "$((BOOT_TIMEOUT_S * 10))" ]; do
        if out=$(docker exec "$container" \
            sendspin-cli status --control-socket /run/sendspin-cli/socket/control.sock 2>/dev/null); then
            sed -n 's/^client id: //p' <<<"$out"
            return 0
        fi
        sleep 0.1
        waited=$((waited + 1))
    done
    show_logs "$container"
    fail 'sendspin-cli status never answered'
}

# What a user does by hand: read the token off the player and paste it into the server. Written
# through a rename so the stand-in, which polls for the file, never reads half of it.
hand_token_to_server() {
    local container=$1
    pairing_token_of "$container" >"${SERVER_TOKEN_FILE}.tmp"
    mv "${SERVER_TOKEN_FILE}.tmp" "$SERVER_TOKEN_FILE"
}

# Upstream logs the token once at startup while nothing is paired, and the brief this image is
# held to accepts that one line: the add-on log is admin-only. Anything past it is a line of
# ours, or a file of ours, that carries a credential which pairs any server with this player.
assert_token_kept_private() {
    local container=$1 token=$2
    local count files

    count=$(grep -c -F -e "$token" "$(logs_of "$container")" || true)
    if [ "$count" -gt 1 ]; then
        fail "the pairing token is in the container log $count times -- only upstream's one startup line may carry it"
    fi
    pass 'the pairing token is in the log no more than upstream says it once'

    # -D skip, for the control socket that sits below the rendered config.
    files=$(docker exec "$container" grep -r -l -D skip -F -e "$token" /data /run/sendspin-cli || true)
    if [ -n "$files" ]; then
        fail "the pairing token was written to $(tr '\n' ' ' <<<"$files")"
    fi
    pass 'and no file under /data or /run/sendspin-cli carries it'
}

# ==============================================================================
# Starting a player
# ==============================================================================

# Removes the player, and stops the stand-ins, of the check before this one. The checks run
# strictly in sequence and never want two players at once.
retire_player() {
    if [ -n "$PLAYER" ]; then
        docker rm --force --volumes "$PLAYER" >/dev/null 2>&1 || true
    fi
    PLAYER=''
    stop_supervisor
    stop_server
}

# Starts a player with the given options and leaves its container name in $PLAYER. Options are
# named key=value pairs, and an option left out is one the user did not set -- so the image's own
# default applies, which is worth being able to test.
#
# This is the only place the two --mode paths differ, so a check says what it wants and never how
# it is delivered.
#
# The name comes back in a global rather than on stdout because a command substitution would run
# all of this in a subshell, where the container it started is tracked for cleanup in a copy of
# the list that dies with it.
start_player() {
    local name='' output='' log_level='' server='' apparmor='' stream='' data=''
    local buffer_ms='' port='' web_port='' audio_format='' legacy_id='' allow_unpaired='' input='' input_source=''
    local input_card_profile='' pulse=''
    local hook_start='' hook_stop=''
    local local_pairing='' local_pairing_port='' local_pairing_address='' socket_dir='' user_id='' user_group=''
    local keep_output_alive='' release_device='' alsa_mixer='' alsa_mixer_curve=''
    local host_bus=''
    local pair key value
    local -a args
    local -a standalone_env=()

    for pair in "$@"; do
        key=${pair%%=*}
        value=${pair#*=}
        case $key in
            name) name=$value ;;
            output) output=$value ;;
            log_level) log_level=$value ;;
            server) server=$value ;;
            buffer_ms) buffer_ms=$value ;;
            port) port=$value ;;
            web_port) web_port=$value ;;
            PULSE_MODE | WEB_HOST | WEB_ALLOW_LOCAL_ADMIN | MOCK_HARDWARE)
                standalone_env+=(--env "$pair") ;;
            web_admin_token) standalone_env+=(--env WEB_ADMIN_TOKEN) ;;
            audio_format) audio_format=$value ;;
            legacy_id) legacy_id=$value ;;
            allow_unpaired) allow_unpaired=$value ;;
            input) input=$value ;;
            input_source) input_source=$value ;;
            input_card_profile) input_card_profile=$value ;;
            pulse) pulse=$value ;;
            hook_start) hook_start=$value ;;
            hook_stop) hook_stop=$value ;;
            local_pairing) local_pairing=$value ;;
            local_pairing_port) local_pairing_port=$value ;;
            local_pairing_address) local_pairing_address=$value ;;
            socket_dir) socket_dir=$value ;;
            user_id) user_id=$value ;;
            user_group) user_group=$value ;;
            keep_output_alive) keep_output_alive=$value ;;
            release_device) release_device=$value ;;
            alsa_mixer) alsa_mixer=$value ;;
            alsa_mixer_curve) alsa_mixer_curve=$value ;;
            stream) stream=$value ;;
            apparmor) apparmor=$value ;;
            data) data=$value ;;
            host_bus) host_bus=$value ;;
            *) fail "start_player: unknown option '$key'" ;;
        esac
    done

    retire_player
    PLAYER="${RUN_PREFIX}-player-${CHECKS}"
    args=(--detach --name "$PLAYER")

    # Any non-empty `stream=` asks for a player a stream will actually run on, which is a
    # stand-in server to dial out to. It is spelled as a want rather than as a server value for
    # the same reason every other pair here is: the check says what it needs, not how it is
    # wired up. Presence rather than value, as `apparmor=` beside it also is.
    if [ -n "$stream" ]; then
        [ -z "$server" ] || fail 'start_player: stream= and server= both name a server'
        start_server
        server="${SERVER_HOST}:${SERVER_PORT}"
        args+=(--add-host "${SERVER_HOST}:host-gateway")
    fi

    # The one argument here that is not a player option: it is a `docker run` flag, and it is
    # delivered the same way in both modes because it has nothing to do with where the options
    # came from. It lives here rather than in the caller so that a check still says what it wants
    # and never how the container is started.
    if [ -n "$apparmor" ]; then
        args+=(--security-opt "apparmor=$apparmor")
    fi

    # A named volume on /data, which is what both deployments give the player: the add-on's
    # persistent directory, and `local-audio-data` in the Compose file. Named by the check so that
    # a second container can be given the same one.
    if [ -n "$data" ]; then
        docker volume inspect "$data" >/dev/null 2>&1 || {
            docker volume create "$data" >/dev/null || fail "could not create the volume $data"
            VOLUMES+=("$data")
        }
        args+=(--volume "$data:/data")
    fi

    # A stand-in for the host's system bus, mapped in the two ways docker-compose.yml allows: the
    # whole directory, or the socket alone. Writable, unlike the Compose file's `:ro`, so that a
    # removal the image should never attempt would succeed and show. `z` because a host enforcing
    # SELinux otherwise hides the socket, and the check would pass on one the image never saw.
    case $host_bus in
        '') ;;
        dir) args+=(--volume "$HOST_BUS_DIR:/var/run/dbus:z") ;;
        socket) args+=(--volume "$HOST_BUS_DIR/system_bus_socket:/var/run/dbus/system_bus_socket:z") ;;
        *) fail "start_player: host_bus is dir or socket, not '$host_bus'" ;;
    esac

    # A PulseAudio socket and the stand-in pactl that answers on it, in place of the audio
    # plugin's. Copied out of the repo so that `z` relabels the copy rather than the source.
    case $pulse in
        '') ;;
        fake)
            start_fake_pulse
            args+=(--volume "$FAKE_PULSE_DIR:/run/audio:z")
            args+=(--volume "$WORK_DIR/pactl:/usr/bin/pactl:ro,z")
            ;;
        *) fail "start_player: pulse is fake, not '$pulse'" ;;
    esac

    # Not an option in either mode, so delivered the same way in both: the add-on's default is the
    # hassio bridge, which no container here has.
    if [ -n "$local_pairing_address" ]; then
        args+=(--env "SENDSPIN_LOCAL_PAIRING_ADDRESS=$local_pairing_address")
    fi

    # The same: the image reads it from the environment, whichever mode the options came in.
    if [ -n "$socket_dir" ]; then
        args+=(--env "SENDSPIN_SOCKET_DIR=$socket_dir")
    fi

    if [ -n "$user_id" ]; then args+=(--env "SENDSPIN_USER_ID=$user_id"); fi
    if [ -n "$user_group" ]; then args+=(--env "SENDSPIN_USER_GROUP=$user_group"); fi
    if [ -n "$web_port" ]; then args+=(--env "WEB_PORT=$web_port"); fi

    # `audio_format` is served here too, though it is not an add-on option: a check can then
    # assert that the add-on does not take it even when a Supervisor offers it, which is a
    # stronger statement about the split than never offering it would be.
    if [ "$MODE" = addon ]; then
        start_supervisor "name=$name" "output=$output" "log_level=$log_level" \
            "server=$server" "buffer_ms=$buffer_ms" "port=$port" "audio_format=$audio_format" \
            "allow_unpaired=$allow_unpaired" "input=$input" "input_source=$input_source" \
            "input_card_profile=$input_card_profile" \
            "hook_start=$hook_start" "hook_stop=$hook_stop" \
            "local_pairing=$local_pairing" "local_pairing_port=$local_pairing_port" \
            "keep_output_alive=$keep_output_alive" "release_device=$release_device" \
            "alsa_mixer=$alsa_mixer" "alsa_mixer_curve=$alsa_mixer_curve"
        args+=(--add-host "${SUPERVISOR_HOST}:host-gateway")
        args+=(--env "SUPERVISOR_TOKEN=$SUPERVISOR_TOKEN")
        args+=(--env "SUPERVISOR_API=http://${SUPERVISOR_HOST}:${SUPERVISOR_PORT}")
    else
        args+=("${standalone_env[@]}")
        if [ -n "$name" ]; then args+=(--env "SENDSPIN_NAME=$name"); fi
        if [ -n "$output" ]; then args+=(--env "SENDSPIN_OUTPUT=$output"); fi
        if [ -n "$log_level" ]; then args+=(--env "SENDSPIN_LOG_LEVEL=$log_level"); fi
        if [ -n "$server" ]; then args+=(--env "SENDSPIN_SERVER=$server"); fi
        if [ -n "$buffer_ms" ]; then args+=(--env "SENDSPIN_BUFFER_MS=$buffer_ms"); fi
        if [ -n "$port" ]; then args+=(--env "SENDSPIN_PORT=$port"); fi
        if [ -n "$audio_format" ]; then args+=(--env "SENDSPIN_AUDIO_FORMAT=$audio_format"); fi
        if [ -n "$legacy_id" ]; then args+=(--env "SENDSPIN_ID=$legacy_id"); fi
        if [ -n "$allow_unpaired" ]; then
            args+=(--env "SENDSPIN_ALLOW_UNPAIRED=$allow_unpaired")
        fi
        if [ -n "$input" ]; then args+=(--env "SENDSPIN_INPUT=$input"); fi
        if [ -n "$hook_start" ]; then args+=(--env "SENDSPIN_HOOK_START=$hook_start"); fi
        if [ -n "$hook_stop" ]; then args+=(--env "SENDSPIN_HOOK_STOP=$hook_stop"); fi
        if [ -n "$local_pairing" ]; then args+=(--env "SENDSPIN_LOCAL_PAIRING=$local_pairing"); fi
        if [ -n "$local_pairing_port" ]; then
            args+=(--env "SENDSPIN_LOCAL_PAIRING_PORT=$local_pairing_port")
        fi
        if [ -n "$keep_output_alive" ]; then
            args+=(--env "SENDSPIN_KEEP_OUTPUT_ALIVE=$keep_output_alive")
        fi
        if [ -n "$release_device" ]; then args+=(--env "SENDSPIN_RELEASE_DEVICE=$release_device"); fi
        if [ -n "$alsa_mixer" ]; then args+=(--env "SENDSPIN_ALSA_MIXER=$alsa_mixer"); fi
        if [ -n "$alsa_mixer_curve" ]; then
            args+=(--env "SENDSPIN_ALSA_MIXER_CURVE=$alsa_mixer_curve")
        fi
    fi

    CONTAINERS+=("$PLAYER")
    LAST_RUN_ARGS=("${args[@]}")
    docker run "${args[@]}" "$IMAGE" >/dev/null || fail "could not start $IMAGE"

    if [ -n "$stream" ]; then
        hand_token_to_server "$PLAYER"
    fi
}

# A socket for the image's `[ -S ]` test to find, left behind by a listener that has gone: the
# stand-in pactl never connects to it. Fresh per player, so no call log carries over.
start_fake_pulse() {
    rm -rf "$FAKE_PULSE_DIR"
    mkdir -p "$FAKE_PULSE_DIR"
    python3 -c 'import socket, sys; socket.socket(socket.AF_UNIX).bind(sys.argv[1])' \
        "$FAKE_PULSE_DIR/pulse.sock" || fail 'could not create the stand-in PulseAudio socket'
    install -m 755 "$FAKE_PACTL" "$WORK_DIR/pactl"
}

# Every pactl invocation the stand-in answered in `container`, one per line.
pactl_calls_of() {
    docker exec "$1" cat /tmp/fake-pactl.calls 2>/dev/null || true
}

# Replaces the player with a fresh container started exactly as the last one was, leaving the
# stand-ins and any volume alone. It is what the Supervisor does on an add-on restart and what
# `docker compose up` does on an upgrade: the container goes, and only /data carries over.
recreate_player() {
    local -a args=("${LAST_RUN_ARGS[@]}")
    local i

    docker rm --force "$PLAYER" >/dev/null 2>&1 || true
    PLAYER="${PLAYER}-again"
    for i in "${!args[@]}"; do
        if [ "${args[$i]}" = --name ]; then args[i + 1]=$PLAYER; fi
    done
    CONTAINERS+=("$PLAYER")
    LAST_RUN_ARGS=("${args[@]}")
    docker run "${args[@]}" "$IMAGE" >/dev/null || fail "could not start $IMAGE again"
}

# Waits for Docker to report the container healthy, or `limit` seconds pass. This is the
# HEALTHCHECK instruction's own verdict rather than a direct run of the script it names: a
# malformed CMD leaves a container `starting` forever, and nothing invoking the script by hand
# would notice.
wait_for_health() {
    local container=$1 limit=$2
    local waited=0
    while [ "$waited" -lt "$((limit * 10))" ]; do
        if [ "$(docker inspect --format '{{.State.Health.Status}}' "$container")" = healthy ]; then
            return 0
        fi
        sleep 0.1
        waited=$((waited + 1))
    done
    return 1
}

# Runs the health check script directly and returns its exit status. Where the wait above asserts
# Docker's verdict, this asserts the script's -- which is the only way to get one out of a
# container Docker has not got round to probing yet.
healthcheck() {
    docker exec "$1" /usr/bin/container-healthcheck
}

wait_for_healthcheck() {
    local container=$1 limit=$2
    local waited=0
    while [ "$waited" -lt "$((limit * 10))" ]; do
        if healthcheck "$container" >/dev/null 2>&1; then
            return 0
        fi
        sleep 0.1
        waited=$((waited + 1))
    done
    return 1
}

# Stops a player the way the Supervisor stops the add-on, and asserts it got there under its own
# power. Three things have to hold and they fail differently: the container's exit code says
# whether it beat the grace period, the time it took says whether it beat it with anything to
# spare, and the s6 shutdown's own running commentary says whether every service went down or the
# list stopped part-way through on one that would not answer.
#
# Every daemon decision runs this, not just the advertise one. The `s6-pause` decisions bring a
# different set of processes down, and nothing else in this suite ever stops them.
assert_clean_stop() {
    local container=$1
    local log service elapsed

    SECONDS=0
    docker stop --timeout "$STOP_TIMEOUT_S" "$container" >/dev/null ||
        fail "docker stop exited $? -- s6 did not shut the services down"
    elapsed=$SECONDS

    # `docker stop` returns 0 even where it gave up waiting and sent SIGKILL, so its own status
    # proves nothing. The container's does: a killed one reports 137.
    assert_exit_code "$container" 0 'the container stops cleanly within the grace period'

    # Beating the deadline is not the same as beating it with room to spare: a shutdown that has
    # crept most of the way to the grace passes the line above and takes a 137 on the first host
    # slower than this one. The margin is asserted rather than left to be met by luck.
    if [ "$elapsed" -gt "$STOP_BUDGET_S" ]; then
        show_logs "$container"
        fail "the shutdown took ${elapsed}s, past the ${STOP_BUDGET_S}s budget -- it is inside the ${STOP_TIMEOUT_S}s grace by luck rather than by design"
    fi
    pass "the shutdown took ${elapsed}s, inside the ${STOP_BUDGET_S}s budget"

    # The container has exited, so its log is complete -- a line that is not there now never
    # arrives, and there is nothing to wait for.
    log=$(logs_of "$container")
    for service in sendspin-cli avahi dbus; do
        if ! grep -F -e "service ${service} successfully stopped" "$log" >/dev/null; then
            show_logs "$container"
            fail "the s6 shutdown never brought ${service} down -- it ended part-way through"
        fi
        pass "the ${service} service stopped on request rather than being killed"
    done
}

# ==============================================================================
# The add-on's own AppArmor profile
# ==============================================================================
#
# Nothing else in this repository ever runs a process under the profile. Every `docker run` above
# is unconfined, which is what a Compose user gets, and apparmor_check.sh only compiles the file
# and throws the result away. The installed add-on is confined on every start, so a rule that
# denies part of the shutdown fails there while the whole of this suite stays green -- which is
# exactly how a 137 on every Stop survived three releases.

# Whether this runner can confine anything at all, leaving why it cannot in APPARMOR_UNAVAILABLE
# for the caller to skip on. Nothing here refuses on its own: `--require-apparmor` is the single
# switch that turns any of these into a failure, so a developer who did not ask for strictness
# gets told what is missing rather than a red run.
apparmor_available() {
    [ -f "$APPARMOR_SOURCE" ] || fail "no profile at $APPARMOR_SOURCE"
    APPARMOR_UNAVAILABLE=''

    if [ "$(cat /sys/module/apparmor/parameters/enabled 2>/dev/null)" != Y ]; then
        APPARMOR_UNAVAILABLE='this kernel enforces no AppArmor profile'
        return 1
    fi

    if ! command -v apparmor_parser >/dev/null; then
        APPARMOR_UNAVAILABLE='this kernel has AppArmor but apparmor_parser is not installed -- install the apparmor package'
        return 1
    fi

    # Loading a profile needs CAP_MAC_ADMIN. Already held where a runner runs the suite as root,
    # so sudo is reached for only when it is not.
    if [ "$(id -u)" -ne 0 ]; then
        if ! { command -v sudo >/dev/null && sudo -n true 2>/dev/null; }; then
            APPARMOR_UNAVAILABLE='loading a profile needs root, and passwordless sudo is not available here'
            return 1
        fi
        APPARMOR_SUDO=(sudo -n)
    fi

    # Stated rather than inherited from whatever the last command above happened to return: a
    # line appended here could otherwise turn availability into a skip with no reason to print.
    return 0
}

# Loads the profile into the kernel under a Supervisor-style slug, and records it for cleanup.
#
# The rename is not cosmetic: install_apparmor() rewrites the name to the installed slug before
# loading, so the profile is never in force under the name it is written with. Loading it as
# written would test a name the add-on never runs as.
load_apparmor_profile() {
    local original rendered="$WORK_DIR/$APPARMOR_SLUG"

    original="$(awk '{ sub(/\r$/, "") } /^profile [^ ]+/ { print $2; exit }' "$APPARMOR_SOURCE")"
    [ -n "$original" ] || fail "no top-level profile in $APPARMOR_SOURCE"

    # Keyed on the name, not on the indentation: awk strips leading blanks, so `$1` is
    # "profile" on the three child profiles too, and only `$2` tells the top-level one apart.
    awk -v from="$original" -v to="$APPARMOR_SLUG" \
        '{ sub(/\r$/, "") } $1 == "profile" && $2 == from { $2 = to } { print }' \
        "$APPARMOR_SOURCE" >"$rendered"
    grep -q "^profile $APPARMOR_SLUG " "$rendered" ||
        fail "rewriting '$original' to '$APPARMOR_SLUG' did not take"

    ${APPARMOR_SUDO[@]+"${APPARMOR_SUDO[@]}"} apparmor_parser --replace "$rendered" ||
        fail "apparmor_parser could not load the profile as '$APPARMOR_SLUG'"
    APPARMOR_LOADED=$rendered
    pass "the add-on profile is loaded and enforcing as $APPARMOR_SLUG"
}

# Unloaded as soon as the confined check is done rather than left to the trap, so that a failure
# in one of the unconfined checks after it does not print a denials block it has nothing to do
# with. The trap calls this too, for a failure part-way through the check itself, so nothing is
# left in the kernel either way.
unload_apparmor_profile() {
    [ -n "$APPARMOR_LOADED" ] || return 0
    ${APPARMOR_SUDO[@]+"${APPARMOR_SUDO[@]}"} apparmor_parser --remove "$APPARMOR_LOADED" \
        >/dev/null 2>&1 || true
    APPARMOR_LOADED=''
}

# ==============================================================================
# The checks
# ==============================================================================

assert_web_asset() {
    local container=$1 url=$2 type=$3 body=$4 result
    # Keep the decompressed body on the host and capture curl's response metadata separately.
    result=$(docker exec "$container" curl -sS --max-time 5 --noproxy '*' \
        --compressed -H 'Accept-Encoding: gzip' \
        -w '%{stderr}%{http_code} %{content_type} %header{content-encoding}' \
        "$url" 2>&1 >"$body") || fail "could not fetch $url: $result"
    [ "$result" = "200 $type gzip" ] || fail "expected 200 $type gzip for $url, got $result"
    [ -s "$body" ] || fail "empty response from $url"
}

assert_webview() {
    local container=$1 base=$2 page="$WORK_DIR/index.html" asset pattern type code
    assert_web_asset "$container" "$base/" 'text/html; charset=utf-8' "$page"
    for asset in js css svg; do
        case "$asset" in
            js)  pattern='src="(\./assets/[^"]+\.js)"'; type=application/javascript ;;
            css) pattern='href="(\./assets/[^"]+\.css)"'; type=text/css ;;
            svg) pattern='href="(\./favicon\.svg)"'; type=image/svg+xml ;;
        esac
        [[ $(<"$page") =~ $pattern ]] || fail "missing relative $asset reference in the webview"
        assert_web_asset "$container" "$base/${BASH_REMATCH[1]#./}" "$type" "$WORK_DIR/webview.$asset"
    done
    code=$(docker exec "$container" curl -sS --max-time 3 --noproxy '*' \
        -o /dev/null -w '%{http_code}' "$base/assets/missing.js")
    [ "$code" = 404 ] || fail "expected 404 for missing webview asset, got $code"
    pass 'the embedded webview serves its compressed script, stylesheet and favicon'
}

assert_manager() {
    local container=$1 client_id=$2 port=${3:-8096} url code
    local -a curl=(docker exec "$container" curl -sS --max-time 3 --noproxy '*')
    [ -n "$client_id" ] || fail 'no player identity to compare with the manager'
    if [ "$MODE" = addon ]; then port=$INGRESS_PORT; fi
    url="http://127.0.0.1:$port/api"
    code=$("${curl[@]}" -o /dev/null -w '%{http_code}' "$url/health")
    [ "$code" = 200 ] || fail "manager health returned $code"
    assert_webview "$container" "${url%/api}"
    "${curl[@]}" -f "$url/status" | docker exec -i "$container" jq -e '.mode == "basic"' >/dev/null ||
        fail 'manager did not report basic mode'
    if [ "$MODE" = addon ]; then
        code=$("${curl[@]}" --interface 127.0.0.2 -o /dev/null -w '%{http_code}' "$url/status")
        [ "$code" = 403 ] || fail "expected 403 from outside ingress, got $code"
        pass 'the manager accepts 127.0.0.1 but rejects a different source address'
    fi

    # Allow the manager's idle (five-second) poll to catch up with control.sock.
    local attempt
    for ((attempt = 0; attempt < 15; attempt++)); do
        if "${curl[@]}" -f "$url/players" | docker exec -i "$container" jq -e --arg id "$client_id" \
            'length == 1 and .[0].id == "basic" and .[0].running == true and .[0].client_id == $id' >/dev/null; then
            pass 'the healthy Basic Mode manager reports the running player from control.sock'
            return
        fi
        sleep 1
    done
    fail 'the manager never reported the running player identified by control.sock'
}

# The default connection mode, and the one the add-on ships: no server configured, so the player
# advertises itself and waits to be found. Everything the image exists for is on this path -- the
# bundled dbus, avahi-daemon, and the avahi-compat shim the player registers through -- so it is
# asserted end to end as well as by its parts.
check_advertise_mode() {
    local container mode status_out devices_out tui_out token
    step 'advertise mode'
    start_player "name=$PLAYER_NAME" 'output=null' "log_level=$PLAYER_LOG_LEVEL"
    container=$PLAYER

    assert_log "$container" \
        'Starting the bundled dbus and avahi-daemon to advertise this player over mDNS.' \
        'the daemon decision is recorded and says to start them'
    assert_log "$container" "Advertising \"${PLAYER_NAME}\" over mDNS" \
        'the connection mode is logged, with the name quoted as given'
    assert_log "$container" 'listening on port 8928' \
        'the player came up on its port'

    # `mdns: ` and the lower-case verb are both load-bearing. The player's line for the opposite
    # case reads `mdns: Not advertising _sendspin._tcp`, so the bare verb and the service name
    # appear in the log whether or not anything was ever advertised.
    assert_log "$container" 'mdns: advertising _sendspin._tcp' \
        'the player registered its service with the bundled avahi-daemon'

    # The player warns and retries rather than failing when a registration is refused, so the
    # line above can arrive on a second attempt with the first having gone wrong. Nothing about
    # a slow-but-working daemon should read the same as a broken one.
    refute_log "$container" 'could not register' \
        'the registration was not refused on the way there'

    # Neither mode delivers a PulseAudio, so the silent-output check has no socket to find and
    # has to stay quiet. The player being up above is what makes this absence mean something.
    refute_log "$container" 'The Home Assistant audio output this player plays through' \
        'no PulseAudio means the silent-output check says nothing at all'

    # The check also names the output on every start now, which is the line most likely to leak
    # out from under the socket guard, since it does not wait for anything to be wrong first.
    refute_log "$container" 'Playing through sink #' \
        'and it does not name an output it never found either'

    # Nothing else in the image uses `pactl`, so a dropped Dockerfile line would take the
    # warning with it and leave every other check green.
    docker exec "$container" sh -c 'command -v pactl' >/dev/null 2>&1 ||
        fail 'pactl is not in the image -- the silent-output check could never run'
    pass 'pactl is in the image for the silent-output check'

    # `avahi-browse` would be the other half of this -- resolving the record from outside the
    # player -- but the image ships no avahi-utils, and installing them into the container under
    # test would change the subject of the test. The register line above is the daemon's own
    # answer back over D-Bus, so the compat shim, the bus and avahi are all proven by it; what is
    # left unproven is the wire, which a runner with no multicast cannot answer for anyway.
    assert_process "$container" avahi-daemon 'the bundled avahi-daemon is running'
    assert_process "$container" dbus-daemon 'the bundled dbus-daemon is running'

    assert_config_line "$container" "^name = ${PLAYER_NAME}\$" \
        'the name reached the rendered config intact'
    assert_config_line "$container" '^output = null$' \
        'the output reached the rendered config'
    assert_config_line "$container" "^log-level = ${PLAYER_LOG_LEVEL}\$" \
        'the log level reached the rendered config'
    refute_config_line "$container" '^server' \
        'an unset server is left out of the config rather than written empty'

    # The same rule as `server`, for the three keys whose default is upstream's own. A number or
    # a shape written here would be this repo's to keep in step with upstream's for good, so the
    # absence is the assertion that matters -- and it is asserted on the player nothing was
    # configured on, which is the one every user who never opened the settings is running.
    refute_config_line "$container" '^buffer-ms' \
        'an unset buffer is left out, so the player keeps its own default'
    refute_config_line "$container" '^port' \
        'an unset port is left out, so the player keeps its own default'
    refute_config_line "$container" '^audio-format' \
        'an unset audio format is left out rather than pinning a shape nobody asked for'
    refute_config_line "$container" '^allow-unpaired' \
        'unpaired access is left out unless asked for, so a server has to pair'
    assert_log "$container" 'A server must pair with this player before it can play' \
        'and the player says so'

    # Written on every start from neither deployment's configuration, so they are asserted on the
    # unconfigured player: an image that only reported itself properly when configured would be
    # reporting the library's identity to nearly everybody.
    assert_config_line "$container" '^manufacturer = Open Home Foundation$' \
        'the device list names the maker, not the library or a name the server keeps for itself'
    assert_config_line "$container" '^product-name = Local Audio$' \
        'and told what the product is'

    # Read with exec rather than through config_of above: the mode belongs to the container's own
    # copy, and `docker cp` writes a host file whose permissions are the runner's business.
    mode=$(docker exec "$container" stat -c %a /run/sendspin-cli/sendspin-cli.conf)
    [ "$mode" = 600 ] || fail "the rendered config is mode $mode, not 600"
    pass 'the rendered config is readable only by root'

    status_out="$WORK_DIR/${container}.status"
    docker exec "$container" \
        sendspin-cli status --control-socket /run/sendspin-cli/socket/control.sock >"$status_out" 2>&1 ||
        fail "sendspin-cli status exited $? -- $(cat "$status_out")"
    if ! grep -F -e 'output: null' "$status_out" >/dev/null; then
        cat "$status_out" >&2
        fail 'the control socket did not report the configured output'
    fi
    pass 'the control socket answers and reports the configured output'

    if ! grep -E -e '^client id: [A-Za-z0-9_-]{43}$' "$status_out" >/dev/null; then
        cat "$status_out" >&2
        fail 'the control socket reported no client id, or one that is not a 32-byte key'
    fi
    pass 'the player identifies itself by its public key'
    assert_manager "$container" "$(sed -n 's/^client id: //p' "$status_out")"

    token=$(pairing_token_of "$container")
    assert_token_kept_private "$container" "$token"

    # The list the binary itself reports, as against the one the Dockerfile grepped out of a
    # configure log in a stage that no longer exists. It is compile-time information either way
    # -- what it adds is that this is the binary that shipped, in the image that shipped, so a
    # COPY that took the wrong artifact is caught here and nowhere else. `-l` prints it as part
    # of explaining how -o reads its argument.
    devices_out="$WORK_DIR/${container}.devices"
    docker exec "$container" sendspin-cli -l >"$devices_out" 2>&1 ||
        fail "sendspin-cli -l exited $? -- $(cat "$devices_out")"
    if ! grep -F -e 'null, stdout, alsa, pulse, pipewire' "$devices_out" >/dev/null; then
        cat "$devices_out" >&2
        fail 'the shipped player does not offer all five backends this image builds'
    fi
    pass 'the shipped player offers null, stdout, alsa, pulse and pipewire'

    # Built with SENDSPIN_CLI_WITH_TUI=OFF, and the configure log has no line to grep for it.
    tui_out="$WORK_DIR/${container}.tui"
    if docker exec "$container" sendspin-cli tui >"$tui_out" 2>&1 ||
        ! grep -F -e 'this build has no TUI' "$tui_out" >/dev/null; then
        cat "$tui_out" >&2
        fail 'the shipped player has a tui subcommand, which this headless image does not build'
    fi
    pass 'the shipped player was built without the TUI'

    # And the runtime half, which the list above genuinely cannot answer for: every backend
    # library is linked rather than dlopened, so a runtime stage missing one gives a binary that
    # does not start at all -- and `ldd` is the only thing here that says which one, rather than
    # leaving a reader with every check in the suite red and no cause.
    if docker exec "$container" ldd /usr/bin/sendspin-cli 2>&1 | grep -F -e 'not found'; then
        fail 'the shipped player has an unresolved shared library -- a runtime-stage package is missing'
    fi
    pass 'every library the player links resolves in the image that shipped'

    # The ALSA half of the listing. A container with no sound card still has ALSA's own plugin
    # PCMs, `null` among them, so the section is never legitimately empty here.
    if ! grep -E -e '^ALSA PCMs on this host' "$devices_out" >/dev/null; then
        cat "$devices_out" >&2
        fail 'sendspin-cli -l listed no ALSA PCMs at all'
    fi
    pass 'sendspin-cli -l lists the ALSA PCMs'

    healthcheck "$container" >/dev/null || fail "the health check exited $?"
    pass 'the health check passes'

    wait_for_health "$container" "$HEALTH_TIMEOUT_S" || {
        show_logs "$container"
        fail "docker reports the container $(docker inspect \
            --format '{{.State.Health.Status}}' "$container"), not healthy"
    }
    pass 'docker reports the container healthy, so the HEALTHCHECK instruction runs'

    assert_clean_stop "$container"
}

# Waits until `text` has appeared `count` times in a container's output. A restarted container
# keeps the log of its first boot, so a line both boots print says nothing about the second until
# it has been printed twice.
assert_log_count() {
    local container=$1 text=$2 count=$3 what=$4
    local waited=0 seen=0
    while [ "$waited" -lt "$((BOOT_TIMEOUT_S * 10))" ]; do
        seen=$(grep -c -F -e "$text" "$(logs_of "$container")" || true)
        if [ "$seen" -ge "$count" ]; then
            pass "$what"
            return 0
        fi
        sleep 0.1
        waited=$((waited + 1))
    done
    show_logs "$container"
    fail "$what -- '$text' appears $seen times in the container log, not $count"
}

# `docker stop` then `docker start` keeps the container's writable layer, and with it the socket
# the bundled dbus left in /run/dbus (#49). Read as the host's bus, that kept both daemons down
# and the player unadvertised. `recreate_player` cannot catch it: a new container starts on a
# clean layer.
check_stop_and_start() {
    local container
    step 'stop and start of the same container'
    start_player "name=$PLAYER_NAME" 'output=null' "log_level=$PLAYER_LOG_LEVEL"
    container=$PLAYER

    assert_log "$container" 'mdns: advertising _sendspin._tcp' 'the first boot advertised'
    docker stop --timeout "$STOP_TIMEOUT_S" "$container" >/dev/null || fail 'could not stop the player'
    docker start "$container" >/dev/null || fail 'could not start the stopped player again'

    assert_log "$container" 'Cleared the D-Bus socket left at /var/run/dbus/system_bus_socket' \
        "the second boot clears the socket the first boot's dbus left behind"
    assert_log_count "$container" \
        'Starting the bundled dbus and avahi-daemon to advertise this player over mDNS.' 2 \
        'the second boot starts the bundled daemons again'
    assert_log_count "$container" 'mdns: advertising _sendspin._tcp' 2 \
        'the second boot advertises again'
    refute_log "$container" 'Host D-Bus socket present' \
        'the leftover socket is not taken for the host bus'
    assert_process "$container" avahi-daemon 'the bundled avahi-daemon runs after the restart'
    assert_process "$container" dbus-daemon 'the bundled dbus-daemon runs after the restart'
}

# The other side of the stop-and-start fix: a socket under a bind mount is the host's, however it
# got there, and the image must neither take it for its own leftover nor touch it. Nothing listens
# on the stand-in socket, which is the point -- the decision is made from configuration alone.
check_host_bus_mounted() {
    local container how
    step 'a host D-Bus mapped in'
    mkdir -p "$HOST_BUS_DIR"
    rm -f "$HOST_BUS_DIR/system_bus_socket"
    python3 -c 'import socket, sys; socket.socket(socket.AF_UNIX).bind(sys.argv[1])' \
        "$HOST_BUS_DIR/system_bus_socket" || fail 'could not make the stand-in host bus socket'

    for how in dir socket; do
        start_player "name=$PLAYER_NAME" 'output=null' "log_level=$PLAYER_LOG_LEVEL" \
            "host_bus=$how"
        container=$PLAYER

        assert_log "$container" 'Host D-Bus socket present at /var/run/dbus/system_bus_socket' \
            "with the bus mapped in as a $how, the container defers to the host's"
        assert_log "$container" "Advertising \"${PLAYER_NAME}\" over mDNS" 'the player was started'
        refute_log "$container" 'Cleared the D-Bus socket' 'and does not clear the host socket'
        refute_process "$container" avahi-daemon 'the bundled avahi-daemon stays down'
        refute_process "$container" dbus-daemon 'the bundled dbus-daemon stays down'
        [ -S "$HOST_BUS_DIR/system_bus_socket" ] ||
            fail "the host's socket is gone after a container with it mapped in as a $how"
        pass 'the host socket is untouched'
    done
}

# The name a user who never opened the configuration screen ends up with. It is a fixed string
# now rather than the host's name, so nothing outside the image decides it -- which is what makes
# it worth asserting in both modes: add-on mode reaches the same default through an empty `name`
# option rather than through an unset variable.
check_default_name() {
    local container
    step 'the default player name'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL"
    container=$PLAYER

    assert_log "$container" 'Advertising "Local Audio" over mDNS' \
        'a player nobody named advertises itself as Local Audio'
    assert_config_line "$container" '^name = Local Audio$' \
        'and that is the name the rendered config carries'
}

# The output nobody chose. The add-on always has Home Assistant's PulseAudio and reaches it
# natively, sidestepping the ALSA pulse plugin's busy loop (#37); Compose may have no sound
# server at all, so it stays on ALSA's default.
check_default_output() {
    local container expected=default
    [ "$MODE" = addon ] && expected=pulse

    step 'the default output'
    start_player "log_level=$PLAYER_LOG_LEVEL"
    container=$PLAYER

    assert_log "$container" 'over mDNS, waiting for a Music Assistant server to connect.' \
        'the player was started, so its config has been rendered'
    assert_config_line "$container" "^output = ${expected}\$" \
        "an unset output renders as ${expected} in ${MODE} mode"
    refute_log "$container" 'now selects this player' \
        'and nobody is told a name they never wrote changed meaning'
}

# An `mdns:` server is the third of the four daemon decisions and the odd one out: a server is
# configured, so the player does not advertise, and yet the daemons are needed anyway because
# mDNS is how that server's name gets resolved. Leaving them down here would give a player that
# can never find the thing it was told to connect to.
check_mdns_server_mode() {
    local container
    step 'mDNS-resolved server'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" 'server=mdns:Living Room'
    container=$PLAYER

    assert_log "$container" \
        'Starting the bundled dbus and avahi-daemon: the mdns: server value needs mDNS to resolve the server.' \
        'the daemon decision is recorded and says to start them for the lookup'
    assert_log "$container" \
        'Resolving the Music Assistant server over mDNS (mdns:Living Room); this player is not advertised.' \
        'the connection mode is logged as resolving over mDNS'
    assert_log "$container" 'listening on port 8928' 'the player came up on its port'
    assert_process "$container" avahi-daemon 'the bundled avahi-daemon is running for the lookup'
    refute_log "$container" 'mdns: advertising _sendspin._tcp' \
        'the player advertises nothing when it has a server to reach'

    assert_clean_stop "$container"
}

# A fixed server suppresses the mDNS advertisement, which makes the bundled daemons dead weight
# -- so they are never started, and the health check must not go asking for one that is not
# there. The server is unreachable on purpose: what is under test is the decision, not a
# handshake.
check_dial_out_mode() {
    local container
    step 'dial-out mode'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" "server=$UNREACHABLE_SERVER"
    container=$PLAYER

    assert_log "$container" \
        'A fixed server is configured, which suppresses the mDNS advertisement: the bundled dbus and avahi-daemon stay down.' \
        'the daemon decision is recorded and says to keep them down'
    assert_log "$container" "Dialling out to ${UNREACHABLE_SERVER}; this player is not advertised." \
        'the connection mode is logged as dialling out'

    wait_for_healthcheck "$container" "$BOOT_TIMEOUT_S" || {
        show_logs "$container"
        fail 'the health check never passed in dial-out mode'
    }
    pass 'the health check passes without a bundled avahi to ask'

    assert_config_line "$container" "^server = ${UNREACHABLE_SERVER}\$" \
        'the server reached the rendered config'
    assert_log "$container" 'mdns: Not advertising _sendspin._tcp' \
        'the player says it is not advertising, and why'
    refute_log "$container" 'mdns: advertising _sendspin._tcp' \
        'the player advertises nothing when it has a server to dial'
    refute_process "$container" avahi-daemon 'no avahi-daemon is running'
    refute_process "$container" dbus-daemon 'no dbus-daemon is running'

    assert_clean_stop "$container"
}

# A server value can carry credentials, and the connection-mode line is the first thing that gets
# pasted into a support thread -- so that line is written with the userinfo stripped out.
#
# That line only. The player logs the URL it was handed in full, at info level, and that is
# upstream behaviour in a component this repo builds rather than owns; asserting the credential
# appears nowhere in the log would be asserting something this image cannot deliver. What it can
# deliver is its own line, and a config file only root can read.
check_credentials_are_kept_out_of_the_mode_line() {
    local container
    step 'credentials in a server value'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" "server=$CREDENTIALLED_SERVER"
    container=$PLAYER

    assert_log "$container" \
        'Dialling out to ws://192.0.2.1:8927/sendspin; this player is not advertised.' \
        'the connection mode is logged with the userinfo stripped'
    refute_log "$container" "Dialling out to ws://user:${CREDENTIAL}" \
        'the line this image writes carries no credentials'
    assert_config_line "$container" "^server = ${CREDENTIALLED_SERVER}\$" \
        'the credentials still reach the player, which needs them'
}

# An option value that would rewrite the configuration rather than fill it in: a newline turns
# one option into two config keys, and an injected `server` flips the connection mode and takes
# the advertisement with it without saying so. Refused rather than escaped, and the refusal has
# to stop the container -- a player started on a config somebody else wrote is worse than one
# that never started at all.
#
# One case per option that reaches the guard by a different route: `name` is read straight from
# the option source, and `hook_start` is the one whose value is a command in the first place --
# which makes it the option most likely to be written by hand around a quoted string, and the
# one where a reader might reasonably think the guard was doing more than it is. It is not: it
# refuses the newline, and says nothing about what the command itself may do.
check_newline_in_an_option() {
    local container case option variable
    local -a cases=('name|SENDSPIN_NAME' 'hook_start|SENDSPIN_HOOK_START')

    # Compose-only, so the add-on would ignore it rather than refuse it.
    if [ "$MODE" = standalone ]; then
        cases+=('alsa_mixer|SENDSPIN_ALSA_MIXER')
    fi

    for case in "${cases[@]}"; do
        option=${case%%|*}
        variable=${case#*|}

        step "a newline in the ${option} option"
        start_player "${option}=x
server = evil" 'output=null'
        container=$PLAYER

        wait_for_exit "$container" "$EXIT_TIMEOUT_S" || {
            show_logs "$container"
            fail "a ${option} carrying a newline left the container running"
        }
        pass "an option carrying a newline stops the container"

        assert_exit_code "$container" 1 'the container exits 1 on a refused option'
        assert_log "$container" \
            "${variable} contains a newline, which would inject configuration keys." \
            'the log names the option it refused, and why'
        refute_log "$container" 'listening on port 8928' \
            'no player was started on the injected config'
    done
}

# The one tuning value both deployments offer, so it is asserted in both. The range is the
# player's own, and the refusal is the half that earns its keep: the add-on's schema holds a value
# to that range before it ever arrives, and Compose has nothing at all in front of it, so the
# shared read is the only place the two are held to the same standard.
check_buffer_ms() {
    local container case value message

    step 'a configured audio buffer'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" 'buffer_ms=250'
    container=$PLAYER
    assert_log "$container" 'listening on port 8928' 'the player came up on its port'
    assert_config_line "$container" '^buffer-ms = 250$' \
        'the buffer reached the rendered config under the key the player reads'

    # Refused here rather than passed on, because a value the player rejects is a container that
    # restarts into the same rejection, reported in the player's words about a config file the
    # user never wrote rather than in ours about the value they did set.
    #
    # One case per reason the guard has to refuse, because they are separate branches of it. The
    # last is the one the length test exists for and the only case that would still pass without
    # it: past 64 bits the shell's own arithmetic wraps, so 2^64 + 100 reads as an obedient 100.
    for case in \
        'abc|SENDSPIN_BUFFER_MS is "abc", which is not a whole number of milliseconds.' \
        '9|SENDSPIN_BUFFER_MS is 9, outside the 10 to 2000 milliseconds the player accepts.' \
        '2001|SENDSPIN_BUFFER_MS is 2001, outside the 10 to 2000 milliseconds the player accepts.' \
        '18446744073709551716|SENDSPIN_BUFFER_MS is 18446744073709551716, outside the 10 to 2000 milliseconds the player accepts.'; do
        value=${case%%|*}
        message=${case#*|}

        step "the audio buffer ${value}"
        start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" "buffer_ms=${value}"
        container=$PLAYER

        wait_for_exit "$container" "$EXIT_TIMEOUT_S" || {
            show_logs "$container"
            fail "a buffer of ${value} left the container running"
        }
        assert_exit_code "$container" 1 "the container exits 1 on a buffer of ${value}"
        assert_log "$container" "$message" 'the log names the value it refused, and why'
        refute_log "$container" 'listening on port 8928' \
            'no player was started on a buffer the player would have refused anyway'
    done
}

# The control socket has a directory to itself, because that directory is what the add-on shares
# with other apps and what a Compose user may put on a volume: anything else in it is shared too.
# The rendered config can carry a server's credentials, so it is the one whose absence is named.
# A directory moved by SENDSPIN_SOCKET_DIR has to be found by the health check as well as by the
# player, and a relative one is refused because the two would resolve it differently.
check_control_socket_dir() {
    local container listing

    step 'the control socket directory'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL"
    container=$PLAYER
    client_id_of "$container" >/dev/null
    listing=$(docker exec "$container" ls -A /run/sendspin-cli/socket | sort | tr '\n' ' ')
    if [ "$listing" != 'control.sock control.sock.lock ' ]; then
        fail "the socket directory holds '${listing}' rather than the socket and its lock alone"
    fi
    pass 'the socket directory holds the socket and its lock, and nothing else'
    docker exec "$container" test -f /run/sendspin-cli/sendspin-cli.conf ||
        fail 'the rendered config is not beside the socket directory, where it is kept private'
    pass 'the rendered config stays outside it'

    step 'a control socket directory of its own'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" 'socket_dir=/run/elsewhere'
    container=$PLAYER
    wait_for_healthcheck "$container" "$BOOT_TIMEOUT_S" || {
        show_logs "$container"
        fail 'the health check never found the socket in the directory it was moved to'
    }
    pass 'the health check finds the socket where SENDSPIN_SOCKET_DIR put it'
    docker exec "$container" test -S /run/elsewhere/control.sock ||
        fail 'no control socket in /run/elsewhere'
    if docker exec "$container" test -e /run/sendspin-cli/socket/control.sock; then
        fail 'a control socket was left in the default directory as well'
    fi
    pass 'the socket is in that directory, and not in the default one'

    step 'a relative control socket directory'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" 'socket_dir=relative/dir'
    container=$PLAYER
    wait_for_exit "$container" "$EXIT_TIMEOUT_S" || {
        show_logs "$container"
        fail 'a relative socket directory left the container running'
    }
    assert_exit_code "$container" 1 'the container exits 1 on a relative socket directory'
    assert_log "$container" 'SENDSPIN_SOCKET_DIR is "relative/dir", which is not an absolute path.' \
        'the log names the value it refused, and why'
    refute_log "$container" 'listening on port 8928' 'no player was started on it'
}

# The player's own port, set by an environment variable under Compose and by the `port` option in
# the add-on. The refusals are the shape and the range the pairing port is held to, plus the one
# thing two listeners cannot do, which is share a port (including against the default 8928 when
# `port` is unset). The add-on's schema refuses a bad value before it arrives, which the stand-in
# Supervisor does not, so it is the shared read that is under test in both modes. The player has to
# come up on the port it was given, and not merely have it rendered: `port` is a key the image
# writes and the player reads, and only the log shows the second half.
check_port() {
    local container case value message

    step 'a configured port'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" 'port=18928'
    container=$PLAYER
    assert_log "$container" 'listening on port 18928' 'the player came up on the port it was given'
    assert_config_line "$container" '^port = 18928$' \
        'the port reached the rendered config under the key the player reads'
    refute_log "$container" 'listening on port 8928' 'and not on its default'

    # A leading zero is decimal, as in the pairing port: `10#` is what keeps 09000 from being read as
    # an octal number that does not exist.
    step 'a port with a leading zero'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" 'port=09000'
    container=$PLAYER
    assert_log "$container" 'listening on port 9000' 'a leading zero is read as decimal'
    assert_config_line "$container" '^port = 9000$' 'and rendered without it'

    for case in \
        'abc|SENDSPIN_PORT is "abc", which is not a port number.' \
        '80|SENDSPIN_PORT is 80, outside 1024 to 65535.' \
        '65536|SENDSPIN_PORT is 65536, outside 1024 to 65535.' \
        '18446744073709560544|SENDSPIN_PORT is 18446744073709560544, outside 1024 to 65535.'; do
        value=${case%%|*}
        message=${case#*|}

        step "the port ${value}"
        start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" "port=${value}"
        container=$PLAYER

        wait_for_exit "$container" "$EXIT_TIMEOUT_S" || {
            show_logs "$container"
            fail "a port of ${value} left the container running"
        }
        assert_exit_code "$container" 1 "the container exits 1 on a port of ${value}"
        assert_log "$container" "$message" 'the log names the value it refused, and why'
        refute_log "$container" 'listening on port' 'no player was started on a port that is not one'
    done

    step 'the player port as the pairing port'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" 'port=8931' \
        'local_pairing=true' 'local_pairing_address=127.0.0.1' 'local_pairing_port=8931'
    container=$PLAYER
    wait_for_exit "$container" "$EXIT_TIMEOUT_S" || {
        show_logs "$container"
        fail 'the same port for the player and the pairing token left the container running'
    }
    assert_exit_code "$container" 1 'the container exits 1 when two listeners are given one port'
    assert_log "$container" 'The player port and the local pairing port are both 8931' \
        'the log names both, and why'

    step 'the default player port as the pairing port'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" \
        'local_pairing=true' 'local_pairing_address=127.0.0.1' 'local_pairing_port=8928'
    container=$PLAYER
    wait_for_exit "$container" "$EXIT_TIMEOUT_S" || {
        show_logs "$container"
        fail 'setting the pairing port to the default player port 8928 left the container running'
    }
    assert_exit_code "$container" 1 'the container exits 1 when the pairing port collides with default 8928'
    assert_log "$container" 'The player port and the local pairing port are both 8928' \
        'the log names the collision against the default player port'

    # The same two numbers with nothing served on the second one are not a collision.
    step 'the pairing port as the player port, with local pairing off'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" 'port=8929' 'local_pairing=false'
    container=$PLAYER
    assert_log "$container" 'listening on port 8929' \
        'a port the pairing endpoint is not serving is free for the player'
}

# Who the player runs as. Compose only: the add-on ignores the variables. The health check and the
# control socket have to keep working once the player is not root.
check_player_user() {
    local container expected owner value

    expected='1234:1235'
    [ "$MODE" = addon ] && expected='0:0'

    step 'a player user'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" 'user_id=1234' 'user_group=1235' \
        'web_port=18096'
    container=$PLAYER
    assert_manager "$container" "$(client_id_of "$container")" 18096
    wait_for_healthcheck "$container" "$BOOT_TIMEOUT_S" || {
        show_logs "$container"
        fail 'the health check failed with a player user set'
    }
    owner=$(docker exec "$container" stat -c %u:%g /run/sendspin-cli/socket/control.sock)
    [ "$owner" = "$expected" ] || fail "the control socket belongs to $owner, not $expected"
    pass "the control socket belongs to $expected"

    [ "$MODE" = addon ] && return 0

    # An id the image has no account for: the bundled bus turns such a client away unless the
    # image gives it a passwd entry, and the health check cannot see that it did.
    assert_log "$container" 'mdns: advertising _sendspin._tcp' \
        'a user the image has no account for still registers over mDNS'

    # The lock file outlives a clean stop. On a volume it is root's from the first start, and a
    # player that cannot open it carries on without a control socket.
    step 'a player user on a socket directory root used first'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" \
        "data=${RUN_PREFIX}-socket" 'socket_dir=/data/socket'
    container=$PLAYER
    wait_for_healthcheck "$container" "$BOOT_TIMEOUT_S" || {
        show_logs "$container"
        fail 'the health check failed with the socket directory on a volume'
    }
    docker stop --time 10 "$container" >/dev/null || fail 'could not stop the root player'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" \
        "data=${RUN_PREFIX}-socket" 'socket_dir=/data/socket' 'user_id=1234'
    container=$PLAYER
    wait_for_healthcheck "$container" "$BOOT_TIMEOUT_S" || {
        show_logs "$container"
        fail 'the player has no control socket in a directory root left a lock in'
    }
    owner=$(docker exec "$container" stat -c %u:%g /data/socket/control.sock.lock)
    [ "$owner" = '1234:1234' ] || fail "the lock root left belongs to $owner, not 1234:1234"
    pass 'the lock root left is handed over, and the player has its control socket'

    for value in 0 abc 65535; do
        step "the player user ${value}"
        start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" "user_id=${value}"
        container=$PLAYER
        wait_for_exit "$container" "$EXIT_TIMEOUT_S" || {
            show_logs "$container"
            fail "a player user of ${value} left the container running"
        }
        assert_exit_code "$container" 1 "the container exits 1 on a player user of ${value}"
        assert_log "$container" "SENDSPIN_USER_ID is \"${value}\"" 'the log names the value it refused'
    done
}

# The value Compose has and the add-on deliberately does not. Add-on mode is served it by the
# stand-in Supervisor and has to ignore it, which says "not an option here" far more firmly than
# never offering it would. The format is one a device-less sink advertises, so what is under test
# is the plumbing rather than a player refusing a shape it could not honour.
check_compose_only_options() {
    local container case option message value

    step 'the Compose-only options'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" 'audio_format=flac:48000:24:2'
    container=$PLAYER
    assert_log "$container" 'listening on port 8928' 'the player came up on its port'

    if [ "$MODE" = addon ]; then
        refute_config_line "$container" '^audio-format' \
            'an audio format is not an add-on option, even with a Supervisor serving one'
    else
        assert_config_line "$container" '^audio-format = flac:48000:24:2$' \
            'the audio format reached the rendered config under the key the player reads'
    fi
    refute_config_line "$container" '^(keep-output-alive|release-device|alsa-mixer)' \
        'no ALSA output option is rendered when none was set'

    # `alsa:null` because upstream refuses a mixer on any output that is not ALSA. There is no
    # card 0 here, so the player parses the whole config and then refuses to open the mixer:
    # that refusal, rather than a parse error, is what shows each key landed where it reads it.
    step 'the Compose-only ALSA output options'
    start_player 'output=alsa:null' "log_level=$PLAYER_LOG_LEVEL" 'keep_output_alive=10' \
        'release_device=true' 'alsa_mixer=0:Master' 'alsa_mixer_curve=cubic'
    container=$PLAYER

    if [ "$MODE" = addon ]; then
        assert_log "$container" 'listening on port 8928' 'the player came up on its port'
        refute_config_line "$container" '^(keep-output-alive|release-device|alsa-mixer)' \
            'the ALSA output options are not add-on options, even with a Supervisor serving them'
    else
        wait_for_exit "$container" "$EXIT_TIMEOUT_S" || {
            show_logs "$container"
            fail 'a mixer on a card that does not exist left the container running'
        }
        assert_log "$container" "cannot open ALSA mixer '0:Master'" \
            'the player read the mixer and refused it, so the config around it parsed'
        assert_config_line "$container" '^keep-output-alive = 10$' \
            'the keep-alive reached the rendered config under the key the player reads'
        assert_config_line "$container" '^release-device = true$' \
            'release-device reached the rendered config under the key the player reads'
        assert_config_line "$container" '^alsa-mixer = 0:Master$' \
            'the mixer reached the rendered config under the key the player reads'
        assert_config_line "$container" '^alsa-mixer-curve = cubic$' \
            'the mixer curve reached the rendered config under the key the player reads'
    fi

    # Our own refusals, so standalone only: the add-on never reads these. Each value is one the
    # player would refuse as well, which is why only the wording proves the early check ran.
    [ "$MODE" = standalone ] || return 0

    for case in \
        'keep_output_alive=abc|SENDSPIN_KEEP_OUTPUT_ALIVE is "abc", which is not a whole number of seconds.' \
        'keep_output_alive=3601|SENDSPIN_KEEP_OUTPUT_ALIVE is 3601, outside the 0 to 3600 seconds the player accepts.' \
        'release_device=yes|SENDSPIN_RELEASE_DEVICE is "yes", which is neither true nor false.' \
        'alsa_mixer_curve=linear|SENDSPIN_ALSA_MIXER_CURVE is "linear", which is neither spec nor cubic.'; do
        option=${case%%|*}
        message=${case#*|}

        step "the ALSA output option ${option}"
        start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" "$option"
        container=$PLAYER

        wait_for_exit "$container" "$EXIT_TIMEOUT_S" || {
            show_logs "$container"
            fail "${option} left the container running"
        }
        assert_exit_code "$container" 1 "the container exits 1 on ${option}"
        assert_log "$container" "$message" 'the log names the value it refused, and why'
    done

    for value in 0 3600; do
        step "a keep-alive of ${value} seconds"
        start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" "keep_output_alive=${value}"
        container=$PLAYER
        assert_log "$container" 'listening on port 8928' 'the player came up on its port'
        assert_config_line "$container" "^keep-output-alive = ${value}\$" \
            'the boundary reached the rendered config unchanged'
    done
}

check_standalone_manager() {
    local url=http://127.0.0.1:8096/api code endpoint
    local -a http
    step 'bundled PulseAudio and standalone write authorization'
    local WEB_ADMIN_TOKEN="smoke-admin-${RUN_PREFIX}"
    export WEB_ADMIN_TOKEN
    start_player PULSE_MODE=bundled web_admin_token=true
    export -n WEB_ADMIN_TOKEN
    wait_for_healthcheck "$PLAYER" 20 || fail 'bundled player did not start'
    docker kill "$PLAYER" >/dev/null
    docker start "$PLAYER" >/dev/null
    wait_for_healthcheck "$PLAYER" 20 || fail 'bundled player did not recover after a forced stop'
    docker exec "$PLAYER" pactl --server=unix:/run/pulse/native info >/dev/null ||
        fail 'bundled PulseAudio is not responding'
    http=(docker exec -i "$PLAYER" curl --noproxy '*' -sS --max-time 5)
    for endpoint in sinks devices; do
        code=$("${http[@]}" -o /dev/null -w '%{http_code}' "$url/$endpoint")
        [ "$code" = 200 ] || fail "bundled $endpoint returned $code"
    done
    code=$("${http[@]}" -X DELETE -o /dev/null -w '%{http_code}' "$url/logs")
    [ "$code" = 401 ] || fail "unauthorized log clear returned $code"
    code=$(printf 'Authorization: Bearer %s\n' "$WEB_ADMIN_TOKEN" |
        "${http[@]}" -H @- -o /dev/null -w '%{http_code}' "$url/sinks/import/scan")
    [ "$code" = 404 ] || fail "unmounted default.pa scan returned $code"
    printf 'Authorization: Bearer %s\n' "$WEB_ADMIN_TOKEN" |
        "${http[@]}" -f -H @- -X DELETE "$url/logs" >/dev/null || fail 'authorized log clear failed'
    [ "$(docker exec "$PLAYER" stat -c %a /run/sendspin-cli/web-admin-token)" = 600 ] ||
        fail 'wrong token file permissions'
    docker exec "$PLAYER" sh -c 'cat /proc/[0-9]*/cmdline 2>/dev/null || :; for p in /proc/[0-9]*; do
        case $(cat "$p/comm" 2>/dev/null) in local-audio-man*|sendspin-cli) cat "$p/environ";; esac
    done' >"$WORK_DIR/processes"
    if grep -aF -e "$WEB_ADMIN_TOKEN" "$WORK_DIR/processes" "$(logs_of "$PLAYER")" >/dev/null; then
        fail 'admin token leaked to logs, command lines or manager/player environment'
    fi
    docker stop --time 10 "$PLAYER" >/dev/null
    assert_exit_code "$PLAYER" 0 'bundled audio stops cleanly'

    step 'unsafe local admin bind'
    start_player output=null WEB_ALLOW_LOCAL_ADMIN=true WEB_HOST=0.0.0.0
    wait_for_exit "$PLAYER" 15 || fail 'unsafe local admin listener stayed up'
    assert_exit_code "$PLAYER" 1 'unsafe local admin bind refused'
    assert_log "$PLAYER" WEB_ALLOW_LOCAL_ADMIN 'startup names the unsafe option'

    step 'mock standalone cards and triggers'
    start_player output=null MOCK_HARDWARE=true WEB_ALLOW_LOCAL_ADMIN=true
    wait_for_healthcheck "$PLAYER" 15 || fail 'mock player did not start'
    http=(docker exec "$PLAYER" curl --noproxy '*' -fsS --max-time 5)
    "${http[@]}" "$url/cards" | docker exec -i "$PLAYER" jq -e 'any(.[]; .card_name == "alsa_card.usb-Topping")' >/dev/null ||
        fail 'mock card missing'
    "${http[@]}" "$url/triggers/discover" | docker exec -i "$PLAYER" jq -e 'any(.[]; .name == "Mock Ro8")' >/dev/null ||
        fail 'mock trigger missing'
    pass 'standalone discovery serves mock cards and triggers'
}

# SENDSPIN_ID chose the client id up to 0.3, and upstream now refuses `id =` outright, since the
# id is the public half of the player's keypair. A Compose file that still sets it has to start
# a player anyway, and say once why the value went nowhere. Standalone only: the add-on never had
# the option.
check_leftover_id() {
    local container count

    step 'a leftover SENDSPIN_ID'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" 'legacy_id=living-room-left'
    container=$PLAYER

    assert_log "$container" 'listening on port 8928' 'the player starts regardless'
    refute_config_line "$container" '^id' 'and nothing reaches the config for upstream to refuse'
    count=$(grep -c -F -e 'SENDSPIN_ID is ignored' "$(logs_of "$container")" || true)
    [ "$count" = 1 ] || {
        show_logs "$container"
        fail "the log says SENDSPIN_ID is ignored $count times, not once"
    }
    pass 'the log says once that SENDSPIN_ID is ignored'
}

# The one way past pairing. Off unless asked for, and rendered only when it is on, so upstream's
# own default stands otherwise. Compose has nothing in front of the value, so the refusal of a
# spelling upstream would not take is asserted there; the add-on's `bool?` schema does that job.
check_allow_unpaired() {
    local container

    step 'unpaired access turned on'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" 'allow_unpaired=true'
    container=$PLAYER
    assert_log "$container" 'Unpaired access is on: any server may play here' \
        'the player lets an unpaired server play'
    assert_config_line "$container" '^allow-unpaired = true$' \
        'because the option reached the config under the key the player reads'

    step 'unpaired access turned off'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" 'allow_unpaired=false'
    container=$PLAYER
    assert_log "$container" 'A server must pair with this player before it can play' \
        'the player still requires pairing'
    refute_config_line "$container" '^allow-unpaired' \
        'and false is left out rather than written'

    [ "$MODE" = standalone ] || return 0

    step 'unpaired access spelled yes'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" 'allow_unpaired=yes'
    container=$PLAYER
    wait_for_exit "$container" "$EXIT_TIMEOUT_S" || {
        show_logs "$container"
        fail 'SENDSPIN_ALLOW_UNPAIRED=yes left the container running'
    }
    assert_exit_code "$container" 1 'the container exits 1 on a value upstream would refuse'
    assert_log "$container" 'SENDSPIN_ALLOW_UNPAIRED is "yes", which is neither true nor false.' \
        'the log names the value it refused, and why'
}

# The two deployments spell the input differently: the add-on's dropdown words, and upstream's
# value under Compose. Every refusal waits on the connection-mode line, which is logged after the
# config is written.
check_input() {
    local container tone=tone
    [ "$MODE" = addon ] && tone=test_tone

    step 'no input asked for'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL"
    container=$PLAYER
    assert_log "$container" 'over mDNS, waiting for a Music Assistant server to connect.' \
        'the player was started, so its config has been rendered'
    refute_config_line "$container" '^input' 'and no input is written'

    step 'the test tone as an input'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" "input=$tone"
    container=$PLAYER
    assert_log "$container" "Input device 'tone' captures" 'the player opens the tone'
    assert_config_line "$container" '^input = tone$' \
        "because $tone reached the config under the key the player reads"

    [ "$MODE" = addon ] || return 0

    step 'the input turned off'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" 'input=off'
    container=$PLAYER
    assert_log "$container" 'over mDNS, waiting for a Music Assistant server to connect.' \
        'the player was started, so its config has been rendered'
    refute_config_line "$container" '^input' 'and off writes no input, not an input called off'

    # No PulseAudio is mapped in here, which is the same answer as one with no input to offer.
    step 'the Audio panel input with nothing to capture'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" 'input=audio_panel'
    container=$PLAYER
    assert_log "$container" 'this player is not offering an input.' \
        'the log says no input is on offer'
    assert_log "$container" 'listening on port 8928' 'and the player runs without one'
    refute_config_line "$container" '^input' 'with no input written'

    step 'a named input with nothing to capture'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" 'input=named_source'         'input_source=bluez_sink.gone'
    container=$PLAYER
    assert_log "$container" 'this player is not offering an input.'         'the log says no input is on offer'
    assert_log "$container" 'listening on port 8928' 'and the player runs without one'
    refute_config_line "$container" '^input' 'with no input written'

    check_input_card_profile
}

# Against the stand-in pactl, which answers as an unplugged HDA card on an output-only profile.
check_input_card_profile() {
    local container calls
    local card=alsa_card.pci-0000_00_1f.3
    local duplex=output:analog-stereo+input:analog-stereo

    step 'the input card profile left empty'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" 'input=audio_panel' 'pulse=fake'
    container=$PLAYER
    assert_log "$container" 'listening on port 8928' 'the player runs'
    calls=$(pactl_calls_of "$container")
    case $calls in
        *'list short sources'*) pass 'the input check reached the stand-in PulseAudio' ;;
        *) fail "the input check never reached the stand-in PulseAudio -- calls: $calls" ;;
    esac
    case $calls in
        *'list cards'* | *set-card-profile*) fail "an empty setting still asked about cards -- calls: $calls" ;;
        *) pass 'and an empty setting asks nothing about cards, let alone switches one' ;;
    esac
    refute_log "$container" 'for the audio input' 'nor logs a word about one'

    step 'an input card profile that does not exist'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" 'input=audio_panel' 'pulse=fake' \
        "input_card_profile=$card:output:analog-stereo+input:nope"
    container=$PLAYER
    assert_log "$container" \
        "Not switching $card to output:analog-stereo+input:nope for the audio input: $card has no profile called output:analog-stereo+input:nope." \
        'it is refused with a line naming it'
    assert_log "$container" "Profiles on $card that keep its output and add an input: $duplex" \
        'and the line after names the one that would work'
    assert_log "$container" 'listening on port 8928' 'and the player runs regardless'
    case $(pactl_calls_of "$container") in
        *set-card-profile*) fail 'a refused profile was switched to anyway' ;;
        *) pass 'with no switch attempted' ;;
    esac

    step 'an input card profile that adds an input'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" 'input=audio_panel' 'pulse=fake' \
        "input_card_profile=$card:$duplex"
    container=$PLAYER
    assert_log "$container" "Switching $card from output:analog-stereo to $duplex for the audio input." \
        'the profile before the switch is logged'
    assert_log "$container" "$card is now on $duplex." 'and the one after'
    calls=$(pactl_calls_of "$container")
    case $calls in
        *"set-card-profile $card $duplex"*) pass 'the card was switched' ;;
        *) fail "the card was never switched -- calls: $calls" ;;
    esac
    case $calls in
        *send-message*) fail "the profile was made sticky -- calls: $calls" ;;
        *) pass 'and never made sticky' ;;
    esac
}

# ==============================================================================
# Local pairing
# ==============================================================================

# `GET /` on address:port from inside the container, printing whatever came back, and failing
# only if nothing accepted the connection. bash's /dev/tcp because the image ships no
# HTTP client, and from inside because the address under test may be the container's loopback.
fetch_pairing_token() {
    local container=$1 address=$2 port=$3
    # shellcheck disable=SC2016 # expanded by the bash inside the container
    docker exec "$container" timeout 10 bash -c '
        exec 3<>"/dev/tcp/$1/$2" 2>/dev/null || exit 7
        printf "GET / HTTP/1.1\r\nHost: %s:%s\r\nConnection: close\r\n\r\n" "$1" "$2" >&3
        timeout 5 cat <&3 || true
    ' _ "$address" "$port"
}

# A token served after a pairing would let whoever fetched it pair a second server.
wait_for_endpoint_to_close() {
    local container=$1 address=$2 port=$3
    local waited=0
    while [ "$waited" -lt "$((BOOT_TIMEOUT_S * 10))" ]; do
        if ! fetch_pairing_token "$container" "$address" "$port" >/dev/null; then
            pass 'and the endpoint closed once it had'
            return 0
        fi
        sleep 0.1
        waited=$((waited + 1))
    done
    show_logs "$container"
    fail "the endpoint on $address:$port still answers after a server paired"
}

# The container's own address on its Docker network: an interface the endpoint must stay off.
container_address_of() {
    local address
    address=$(docker inspect --format '{{range .NetworkSettings.Networks}}{{.IPAddress}}{{end}}' "$1")
    # Rootless Podman can provide a network interface without a bridge entry.
    if [ -z "$address" ]; then
        address=$(docker exec "$1" hostname -I | awk '{ print $1 }')
    fi
    printf '%s\n' "$address"
}

# On Home Assistant OS the endpoint binds the hassio bridge, 172.30.32.1. No container here has
# that address, so the "on" case names loopback instead: an address the stand-in cannot reach and
# the container's own network address can then stand for every interface it must stay off.
check_local_pairing() {
    local container token reply other

    step 'local pairing left at its default'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL"
    container=$PLAYER
    # Logged once the config is written, which the reads below need.
    assert_log "$container" 'Advertising "' 'the player was started'
    if [ "$MODE" = addon ]; then
        assert_log "$container" 'Local pairing is off: 172.30.32.1 is not an address of this host' \
            'the add-on looks for the hassio bridge by default, and says so when it is not there'
    else
        refute_log "$container" 'Local pairing' 'a plain container leaves local pairing off quietly'
    fi
    refute_config_line "$container" '^pairing-token-endpoint' \
        'and no endpoint reached the rendered config'
    assert_log "$container" 'No server is paired yet. Pairing token' \
        'so the token is logged at startup for pairing by hand, as before'

    # No stand-in server here: the endpoint closes once one pairs, and the step after this covers
    # that.
    step 'local pairing on'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" 'local_pairing=true' \
        'local_pairing_address=127.0.0.1' 'local_pairing_port=8931'
    container=$PLAYER
    # Logged by the player, so the config it read is already written.
    assert_log "$container" 'Serving the pairing token on http://127.0.0.1:8931/ until a server pairs' \
        'the player serves the token there'
    assert_config_line "$container" '^pairing-token-endpoint = 127\.0\.0\.1:8931$' \
        'because the endpoint reached the rendered config, on the address and port asked for'

    token=$(pairing_token_of "$container")
    reply=$(fetch_pairing_token "$container" 127.0.0.1 8931) ||
        fail 'nothing accepted a connection on 127.0.0.1:8931'
    if [[ $reply != 'HTTP/1.1 200'* ]] || [[ $reply != *"$token"* ]]; then
        fail "the endpoint did not answer with this player's pairing token"
    fi
    pass 'it answers with the pairing token'

    other=$(container_address_of "$container")
    [ -n "$other" ] || fail "could not read the container's network address"
    if fetch_pairing_token "$container" "$other" 8931 >/dev/null; then
        fail "the endpoint also answers on $other, an address it was not given"
    fi
    pass "and nothing listens on the container's other interface, $other"

    if grep -F -e "$token" "$(logs_of "$container")" >/dev/null; then
        fail 'the pairing token is in the container log while local pairing is on'
    fi
    pass 'the token is not logged: the startup line points at pair-token instead'

    step 'local pairing on, until a server pairs'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" 'stream=yes' 'local_pairing=true' \
        'local_pairing_address=127.0.0.1' 'local_pairing_port=8931'
    container=$PLAYER
    assert_server_reached 'local-pairing 8931' \
        'the hello lists the local pairing role and advertises the port'
    assert_server_reached 'paired' 'the stand-in server paired with the player'
    wait_for_endpoint_to_close "$container" 127.0.0.1 8931

    step 'local pairing turned off'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" 'stream=yes' 'local_pairing=false' \
        'local_pairing_address=127.0.0.1'
    container=$PLAYER
    assert_server_reached 'local-pairing none' 'the hello carries no local pairing role'
    refute_config_line "$container" '^pairing-token-endpoint' \
        'and no endpoint reached the rendered config'
    if fetch_pairing_token "$container" 127.0.0.1 8929 >/dev/null; then
        fail 'something answers on 127.0.0.1:8929 with local pairing off'
    fi
    pass 'and nothing listens on the default port'

    [ "$MODE" = standalone ] || return 0

    step 'local pairing on with no address'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" 'local_pairing=true'
    container=$PLAYER
    wait_for_exit "$container" "$EXIT_TIMEOUT_S" || {
        show_logs "$container"
        fail 'SENDSPIN_LOCAL_PAIRING=true with no address left the container running'
    }
    assert_exit_code "$container" 1 'the container exits 1 rather than guess an address'
    assert_log "$container" 'SENDSPIN_LOCAL_PAIRING is true but SENDSPIN_LOCAL_PAIRING_ADDRESS is empty' \
        'the log says what is missing'
}


# An output the host cannot open is the likeliest way for this image to be misconfigured, and the
# one failure a user cannot see: the Supervisor calls a running container a healthy add-on
# whatever is crash-looping inside it. So the player's error exit halts the container, and that
# is what is asserted -- a stopped add-on with a reason in the log.
check_crash_visibility() {
    local container
    step 'crash visibility'
    start_player 'output=hw:99,0' "log_level=$PLAYER_LOG_LEVEL"
    container=$PLAYER

    wait_for_exit "$container" "$EXIT_TIMEOUT_S" || {
        show_logs "$container"
        fail 'a player that cannot open its output left the container running'
    }
    pass 'a player that cannot open its output stops the container'

    assert_exit_code "$container" 1 "the container carries the player's exit code out"
    assert_log "$container" 'sendspin-cli exited 1; stopping the container.' \
        'the halt says which exit code stopped the container'
}

# The two option values whose *meaning* changed rather than their handling. `pulse` and
# `pipewire` used to fall through to ALSA's plugin PCMs of the same name; now that this image
# builds the native backends, they select those instead. Both routes end at the same server, so
# nothing fails and nothing but the log would ever say the route moved -- which is the whole
# reason the line exists, and why an image that dropped it would look perfectly healthy.
#
# The value has to survive untouched. Rewriting it to `alsa:pulse` on the way to the config would
# pin every existing user to the legacy route for good, and the report above would be describing
# something that had not happened.
#
# Nothing here waits on what the player does with the value, which is why the config read below
# is anchored on the connection-mode line: that is logged after the config is written and before
# the player is exec'd, so it holds whether the player goes on to run or to give up on a server
# that is not there.
check_output_names_that_changed_meaning() {
    local container backend server

    for backend in pulse pipewire; do
        case $backend in
            pulse) server=PulseAudio ;;
            pipewire) server=PipeWire ;;
        esac

        step "the output name $backend"
        start_player "output=$backend" "log_level=$PLAYER_LOG_LEVEL"
        container=$PLAYER

        # Logged immediately after the config is written and before the player is exec'd, so it
        # is what makes the read below race-free without waiting on the player's own fate.
        assert_log "$container" 'over mDNS, waiting for a Music Assistant server to connect.' \
            'the player was started, so its config has been rendered'
        assert_config_line "$container" "^output = ${backend}\$" \
            "the value reached the config unaltered rather than rewritten to alsa:${backend}"

        # Compose users wrote the name themselves; the add-on chooses `pulse` on its own, so
        # telling its users the name changed meaning would be telling them about nothing. The
        # refusal comes after the line above, which is logged after the warning would have been.
        if [ "$MODE" = addon ]; then
            refute_log "$container" 'now selects this player' \
                "the add-on is told nothing about ${backend} changing meaning"
        else
            assert_log "$container" \
                "The output ${backend} now selects this player's native ${server} backend" \
                "the log says ${backend} now means the native ${server} backend"
            assert_log "$container" "alsa:${backend} is that previous behaviour." \
                "and names alsa:${backend} as the way back to what it used to mean"
        fi
    done
}

# The mirror of the check above, on the two values every deployment actually runs: nothing about
# them changed, and a line telling their users their audio moved would be worse than no line at
# all. Each refusal waits on a line the run script logs *after* the point the warning would have
# been logged at, which is what makes the absence mean something rather than merely not-yet.
check_output_names_that_did_not() {
    local container

    step 'the output name null'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL"
    container=$PLAYER
    assert_log "$container" 'listening on port 8928' 'the player came up on its port'
    refute_log "$container" 'now selects this player' \
        'a player on null is told nothing about a backend name that changed meaning'

    step 'the output name default'
    start_player 'output=default' "log_level=$PLAYER_LOG_LEVEL"
    container=$PLAYER
    assert_log "$container" 'over mDNS, waiting for a Music Assistant server to connect.' \
        'the player was started on the default output'
    refute_log "$container" 'now selects this player' \
        'nor is a player on default, which is what both deployments run on'

    # The documented way back, and the value a prefix or substring match would wrongly claim.
    # Only an exact match on the two bare names is right, and this is what says so.
    step 'the output name alsa:pulse'
    start_player 'output=alsa:pulse' "log_level=$PLAYER_LOG_LEVEL"
    container=$PLAYER
    assert_log "$container" 'over mDNS, waiting for a Music Assistant server to connect.' \
        'the player was started on the escape hatch'
    refute_log "$container" 'now selects this player' \
        'the alsa: form carries no warning -- it is what the warning points at'
    assert_config_line "$container" '^output = alsa:pulse$' \
        'and it reaches the config as written'
}

# The stop the add-on actually performs: every service running, under the profile the Supervisor
# installs. The unconfined stops above cannot see this one, because what fails here is a kernel
# denial that only exists once the profile is in force.
#
# The boot is as load-bearing as the stop. A profile that denies avahi its netlink socket leaves
# the daemon restarting once a second, and a stop that lands between two restarts finds nothing
# to bring down and reports every service stopped -- passing while asserting nothing. So the
# player is held until it has advertised, and both daemons are read off the process list, before
# anything is stopped.
#
# The container is on the default bridge, where every other check here is; the add-on runs with
# `host_network: true`. So this covers the profile, not the profile in the network namespace the
# add-on actually has. Asking for the host's namespace in CI would put the player's port on the
# runner, which is a collision this suite has no way to arbitrate.
check_confined_stop() {
    local container port=8096
    step 'stopping under the add-on AppArmor profile'

    if ! apparmor_available; then
        skip "$APPARMOR_UNAVAILABLE, so the confined stop ran nowhere -- the installed add-on is confined on every start"
        return
    fi

    load_apparmor_profile
    start_player "name=$PLAYER_NAME" 'output=null' "log_level=$PLAYER_LOG_LEVEL" \
        "apparmor=$APPARMOR_SLUG"
    container=$PLAYER

    assert_log "$container" 'listening on port 8928' 'the player came up confined'
    assert_log "$container" 'mdns: advertising _sendspin._tcp' \
        'avahi answered the player, so the daemons are up rather than restarting'

    assert_process "$container" 'avahi-daemon' 'avahi-daemon is running at the moment of the stop'
    assert_process "$container" 'dbus-daemon' 'dbus-daemon is running at the moment of the stop'

    # The health check reaches into both daemons -- the player's control socket, then
    # `avahi-daemon --check` -- and Docker calls the add-on unhealthy if it fails. Unconfined it
    # is asserted nowhere else, and confined is the only way it could fail on a profile rule.
    healthcheck "$container" >/dev/null ||
        fail 'the health check does not pass confined -- Docker would call the add-on unhealthy'
    pass 'the health check passes under the profile'

    if [ "$MODE" = addon ]; then port=$INGRESS_PORT; fi
    docker exec "$container" curl -fsS --max-time 5 --noproxy '*' \
        "http://127.0.0.1:$port/api/triggers/discover" |
        docker exec -i "$container" jq -e 'type == "array"' >/dev/null ||
        fail 'confined relay discovery failed to initialize libusb'
    pass 'relay discovery initializes libusb under the profile'

    # Both daemons have dropped to their own users by now, which is the whole of what makes this
    # stop different: signalling them is a CAP_KILL the outer profile has to grant.
    assert_clean_stop "$container"
    unload_apparmor_profile
}

# The two options that are a command rather than data. Both halves are asserted: that an unset
# hook is absent from the rendered config, which is the rule every optional key here follows,
# and that a set one arrives under the key the player reads and is then really run when a
# stream starts and ends.
#
# Running one needs a stream, and a stream needs a server, which is what scripts/fake_server.py
# is. Nothing else in this suite has ever needed one: every other check is about a player that
# has been configured and started, and the two connection-mode checks deliberately aim at an
# address nothing answers on.
check_stream_hooks() {
    local container

    step 'no stream hooks configured'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL"
    container=$PLAYER
    assert_log "$container" 'listening on port 8928' 'the player came up on its port'
    refute_config_line "$container" '^hook-start' \
        'an unset start hook is absent from the rendered config rather than empty'
    refute_config_line "$container" '^hook-stop' \
        'and so is an unset stop hook'

    step 'the stream hooks'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" 'stream=yes' \
        "hook_start=$HOOK_COMMAND" "hook_stop=$HOOK_COMMAND" "data=${RUN_PREFIX}-data"
    container=$PLAYER

    # Logged after the config is written and before the player is exec'd, so it is what makes
    # the two reads below race-free rather than a guess at how far the start has got.
    assert_log "$container" 'Dialling out to' \
        'the player was started, so its config has been rendered'
    assert_config_line "$container" '^hook-start = ' \
        'the start hook reached the rendered config under the key the player reads'
    assert_config_line "$container" '^hook-stop = ' \
        'and so did the stop hook'

    assert_server_reached 'paired' \
        "the stand-in server paired with the token from the player's own pair-token"
    assert_server_reached 'stream-start' 'the stand-in server started a stream on the player'
    assert_log "$container" 'the start hook ran' \
        'the start hook was run, and its output reached the log'
    assert_server_reached 'stream-end' 'the stand-in server ended the stream'
    assert_log "$container" 'the stop hook ran' \
        'the stop hook was run when the stream ended'

    check_identity_survives_recreation
}

# The keypair and the pairing records live in /data/state, so both have to outlive the container
# itself: the Supervisor and Compose both replace it on a restart or an upgrade. Run from the hook
# check because a pairing is only worth asserting where a real server made one.
check_identity_survives_recreation() {
    local before after waited=0 status_out=''

    step 'the identity and pairing survive a new container'
    before=$(client_id_of "$PLAYER")
    recreate_player

    after=$(client_id_of "$PLAYER")
    if [ -z "$before" ] || [ "$before" != "$after" ]; then
        fail "the client id was '$before' and is '$after' in the new container"
    fi
    pass 'the client id is the same in a new container on the same /data'

    while [ "$waited" -lt "$((BOOT_TIMEOUT_S * 10))" ]; do
        status_out=$(docker exec "$PLAYER" \
            sendspin-cli status --control-socket /run/sendspin-cli/socket/control.sock 2>/dev/null || true)
        if grep -F -x -e 'trust: paired' <<<"$status_out" >/dev/null; then
            break
        fi
        sleep 0.1
        waited=$((waited + 1))
    done
    grep -F -x -e 'trust: paired' <<<"$status_out" >/dev/null || {
        printf '%s\n' "$status_out" >&2
        show_logs "$PLAYER"
        fail 'the new container did not reconnect to the stand-in server as paired'
    }
    pass 'and the server it paired with is still paired, with no second pairing'
    refute_log "$PLAYER" 'No server is paired yet' \
        'so the player has no reason to log its token again'
}

# The same thing under the profile the Supervisor installs, and the check this whole change
# turns on. Running a hook is the only exec the player's child profile has, and a denial of it
# is not loud: the container starts, the config renders, the player streams, and the log says
# the hook exited 127 -- the player's account of an execve() it could not complete, which says
# nothing about AppArmor. The kernel's own denial is on the host, where nothing in a container
# log will ever show it. The unconfined check above cannot produce any of that, because the
# rule it turns on is not in force there.
#
# That profile permitted no exec of anything before this change, so deleting its one
# `/usr/bin/** ix` line from local_audio/apparmor.txt is what proves this check tests the grant
# rather than passing regardless: the player then reports the hook as having exited 127, its
# own account of an execve() that failed, and the assertions below go red. The hook runs
# /usr/bin/printf rather than the shell builtin of the same name so that the same one line is
# load-bearing twice over -- for the shell the player execs, and for the program the shell
# execs after it, which is what an amplifier relay's `curl` would be.
check_confined_stream_hooks() {
    local container
    step 'running a stream hook under the add-on AppArmor profile'

    if ! apparmor_available; then
        skip "$APPARMOR_UNAVAILABLE, so the confined hook ran nowhere -- the installed add-on is confined on every start, and the hook exec is the one thing its profile has to permit"
        return
    fi

    load_apparmor_profile
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" 'stream=yes' \
        "hook_start=$HOOK_COMMAND" "hook_stop=$HOOK_COMMAND" "apparmor=$APPARMOR_SLUG"
    container=$PLAYER

    assert_server_reached 'stream-start' 'the confined player connected and was streamed to'
    assert_log "$container" 'the start hook ran' \
        'the profile lets the player execute the hook shell'
    assert_server_reached 'stream-end' 'the stand-in server ended the stream'
    assert_log "$container" 'the stop hook ran' \
        'and the stop hook runs under it too'

    # 127 is what the player reports for a hook whose execve() failed, which is what an
    # AppArmor denial of the exec looks like from inside the container -- there is no other
    # symptom, and the denial itself is only in the host's kernel log. Refuted after the
    # assertions above, so the absence means the exec succeeded rather than not-yet.
    #
    # Just the exit code and not the whole sentence: the player's line is `The start hook
    # [113] exited 127`, with a pid in the middle of it, so a match written around the word
    # `hook` would be an assertion that can never fail.
    refute_log "$container" 'exited 127' \
        'neither hook was refused its exec'

    # The other half of the grant, and the half that is a claim rather than a permission: the
    # profile grants /usr/bin and deliberately not /usr/sbin, so a hook must not be able to run
    # anything out of the latter. 126 rather than 127 because it is the *shell* reporting a
    # command it could not execute, where 127 above was the player reporting a shell it could
    # not execute.
    #
    # This is what turns that exclusion from a comment into something the suite defends. It
    # holds while /usr/sbin is a directory of its own; the day Debian's sbin-merge folds it into
    # /usr/bin, `/usr/bin/** ix` covers it, nologin runs, and this goes red -- which is the
    # point of asserting it rather than trusting the layout.
    step 'a stream hook reaching into /usr/sbin, under the profile'
    start_player 'output=null' "log_level=$PLAYER_LOG_LEVEL" 'stream=yes' \
        'hook_start=/usr/sbin/nologin' "apparmor=$APPARMOR_SLUG"
    container=$PLAYER

    assert_server_reached 'stream-start' 'the confined player connected and was streamed to'
    assert_log "$container" 'exited 126' \
        'a hook cannot run out of /usr/sbin, which the profile grants no exec of'

    # Before the profile leaves the kernel, which is the rule this file states at the top of the
    # AppArmor section: a container still running under a profile keeps it loaded, and the next
    # run would confine against whatever this one left behind.
    retire_player
    unload_apparmor_profile
}

# That the options the checks above asserted really did come over the API, authenticated. Without
# this, add-on mode would still pass on an image that ignored the Supervisor entirely and fell
# through to its defaults -- `null` is not one of those defaults, but a check that never looks at
# who answered cannot say so.
check_supervisor_was_asked() {
    local container
    step 'the options came from the Supervisor'
    start_player "name=$PLAYER_NAME" 'output=null' "log_level=$PLAYER_LOG_LEVEL"
    container=$PLAYER

    assert_log "$container" 'listening on port 8928' 'the player came up on its port'
    assert_supervisor_requests 'the stand-in Supervisor served authenticated options and ingress info'
    assert_config_line "$container" "^name = ${PLAYER_NAME}\$" \
        'the name in the config came from the API rather than the default'
    assert_config_line "$container" '^output = null$' \
        'an output of null survived the fetch as a value rather than becoming a default'
}

# The add-on path's own failure mode, and the reason the options are fetched once rather than per
# key: a Supervisor that cannot be reached must stop the container, not let every option fall
# through to a default and run a player nobody configured.
#
# Unreachable here means refused, from inside the container, which needs nothing of the host and
# happens at once. A black-holed address would instead prove the oneshot's `timeout-up`, at the
# cost of thirty seconds a run; either asserts the same failure.
check_supervisor_unreachable() {
    local container
    step 'unreachable Supervisor'
    retire_player
    container="${RUN_PREFIX}-player-${CHECKS}"
    PLAYER=$container
    CONTAINERS+=("$container")
    docker run --detach --name "$container" \
        --env "SUPERVISOR_TOKEN=$SUPERVISOR_TOKEN" \
        --env 'SUPERVISOR_API=http://127.0.0.1:1' \
        "$IMAGE" >/dev/null || fail "could not start $IMAGE"

    wait_for_exit "$container" "$EXIT_TIMEOUT_S" || {
        show_logs "$container"
        fail 'an add-on that cannot reach the Supervisor left the container running'
    }
    pass 'an add-on that cannot reach the Supervisor stops the container'

    assert_log "$container" 'Could not read the add-on options from the Supervisor.' \
        'the log says the options could not be read'
    refute_log "$container" 'listening on port 8928' \
        'no player was started on defaults nobody chose'
}

main() {
    docker image inspect "$IMAGE" >/dev/null 2>&1 ||
        fail "no such image '$IMAGE' -- build it first, or pass one that exists"

    # The stand-in server runs in both modes -- a stream is not something either option source
    # changes -- so python3 is needed in both, and is checked here rather than inside the
    # add-on branch below where it used to be the stand-in Supervisor's requirement alone.
    [ -f "$FAKE_SERVER" ] || fail "no stand-in server at '$FAKE_SERVER'"
    command -v python3 >/dev/null ||
        fail 'the stream-hook checks need python3 for the stand-in Music Assistant server'
    "$SMOKE_PYTHON" -c 'import aiosendspin.server' 2>/dev/null ||
        fail "the stand-in server needs aiosendspin in $SMOKE_PYTHON -- pip install -r scripts/smoke_requirements.txt into a virtualenv and set SMOKE_PYTHON to its python"

    if [ "$MODE" = addon ]; then
        [ -f "$FAKE_SUPERVISOR" ] || fail "no stand-in Supervisor at '$FAKE_SUPERVISOR'"
    fi

    printf 'smoke: testing %s in %s mode\n' "$IMAGE" "$MODE"

    check_advertise_mode
    check_stop_and_start
    check_host_bus_mounted
    check_default_name
    check_default_output
    check_mdns_server_mode
    check_dial_out_mode
    check_credentials_are_kept_out_of_the_mode_line
    check_newline_in_an_option
    check_output_names_that_changed_meaning
    check_output_names_that_did_not
    check_buffer_ms
    check_control_socket_dir
    check_port
    check_player_user
    check_compose_only_options
    check_allow_unpaired
    check_input
    check_local_pairing
    check_crash_visibility
    check_stream_hooks
    check_confined_stop
    check_confined_stream_hooks
    if [ "$MODE" = addon ]; then
        check_supervisor_was_asked
        check_supervisor_unreachable
    else
        check_standalone_manager
        check_leftover_id
    fi

    if [ "$SKIPPED" -ne 0 ]; then
        printf '\nsmoke: every check that ran passed, %s skipped (%s mode)\n' "$SKIPPED" "$MODE"
        return
    fi
    printf '\nsmoke: every check passed (%s mode)\n' "$MODE"
}

main
