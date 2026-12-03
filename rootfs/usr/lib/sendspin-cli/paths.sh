# shellcheck shell=sh
# Paths shared by common.sh and container-healthcheck so the periodic health
# check does not have to parse the full bash library every 30 seconds.

readonly SENDSPIN_SOCKET_DIR="${SENDSPIN_SOCKET_DIR:-/run/sendspin-cli/socket}"
readonly SENDSPIN_CONTROL_SOCKET="${SENDSPIN_SOCKET_DIR}/control.sock"
readonly SENDSPIN_DAEMON_DECISION=/run/sendspin-cli/bundled-daemons
