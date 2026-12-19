#!/usr/bin/env sh
#
# Runs the host unit tests and repository checks; the same tests as the
# GitHub workflow, for the build host. The event unsubscribe test needs the
# ACAP SDK and runs in the workflow only.
#
#   sh tests/run.sh

set -eu

cd "$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"

CC=${CC:-cc}
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
SAN='-fsanitize=address,undefined -fno-sanitize-recover=all'

run() {
	name=$1
	shift
	echo "== $name"
	# shellcheck disable=SC2086
	$CC "$@" -o "$OUT/$name"
	"$OUT/$name"
}

# Apache matches reverse-proxy paths as prefixes, so a UI file whose name
# starts with an endpoint (settings.js and "settings") is sent to the app's
# API instead of being served.
echo '== UI files clear of the API paths'
for api in $(python3 -c 'import json; print(" ".join(e["apiPath"] for e in json.load(open("app/manifest.json"))["acapPackageConf"]["configuration"]["reverseProxy"]))'); do
	for f in app/html/*; do
		case "$(basename "$f")" in "$api"*)
			echo "app/html/$(basename "$f") is captured by the $api reverse proxy; rename it" >&2
			exit 1
			;;
		esac
	done
done

sh tools/sync-docs.sh --check
sh tools/check-cache-bust.sh

GIO_CFLAGS=$(pkg-config --cflags gio-2.0)
GIO_LIBS=$(pkg-config --libs gio-2.0)

run sparkplug_pb_test -std=c11 -Wall -Wextra -Werror $SAN -Iapp/engine \
	tools/sparkplug_pb_test.c app/engine/sparkplug_pb.c
run modbus_codec_test -std=c11 -Wall -Wextra -Werror $SAN -Iapp/engine \
	tools/modbus_codec_test.c app/engine/modbus_codec.c app/cJSON.c -lm
run overlay_dynamic_test -std=c11 -Wall -Wextra -Werror $SAN -Iapp/engine \
	tools/overlay_dynamic_test.c app/engine/overlay_dynamic.c app/cJSON.c -lm
run scheduler_test -std=gnu11 -Wall -Wextra -Werror $SAN \
	tools/scheduler_test.c app/cJSON.c -lm
run gps_nmea_test -std=c11 -Wall -Wextra -Werror $SAN -Iapp/engine \
	tools/gps_nmea_test.c app/engine/gps_nmea.c -lm
# shellcheck disable=SC2086
run gps_reader_test -std=gnu11 -Wall -Wextra -Werror $SAN $GIO_CFLAGS \
	tools/gps_reader_test.c app/engine/gps.c app/engine/gps_nmea.c app/cJSON.c $GIO_LIBS -lpthread -lm
run rule_secrets_test -std=c11 -Wall -Wextra -Werror $SAN -Iapp/engine \
	tools/rule_secrets_test.c app/engine/rule_secrets.c app/cJSON.c -lm
# shellcheck disable=SC2086
run runner_test -std=gnu11 -Wall -Wextra -Werror $SAN -Iapp/engine $GIO_CFLAGS \
	tools/runner_test.c app/engine/runner.c $GIO_LIBS
# shellcheck disable=SC2086
run http_server_test -std=gnu11 -Wall -Wextra -Werror $SAN $GIO_CFLAGS \
	tools/http_server_test.c app/http.c app/cJSON.c $GIO_LIBS -lm

if pkg-config --exists openssl; then
	run certs_test -std=gnu11 -Wall -Wextra -Werror $SAN -Iapp/engine \
		tools/certs_test.c app/engine/certs.c app/cJSON.c -lssl -lcrypto -lpthread
else
	echo '== certs_test skipped: OpenSSL headers not installed'
fi

echo '== all unit tests passed'
