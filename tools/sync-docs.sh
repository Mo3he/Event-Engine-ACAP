#!/bin/sh
# Regenerate the published manual (docs/help.html) from the in-app manual.
# The two differ only in header navigation; scripting it keeps the site from
# silently drifting when the in-app manual changes (as happened in 1.9.14).
#
#   tools/sync-docs.sh           regenerate docs/help.html
#   tools/sync-docs.sh --check   fail if docs/help.html is out of date (CI)

set -e

repo_root=$(
	CDPATH='' cd -- "$(dirname -- "$0")/.." && pwd
)
src="$repo_root/app/html/help.html"
dst="$repo_root/docs/help.html"

anchor='      <a class="back-link" href="index.html">← Back to App</a>'

if [ ! -f "$src" ]; then
	echo "sync-docs: missing $src" >&2
	exit 1
fi

if ! grep -qF "$anchor" "$src"; then
	echo "sync-docs: navigation anchor not found in $src" >&2
	echo "sync-docs: update the anchor in tools/sync-docs.sh" >&2
	exit 1
fi

tmp=$(mktemp)
trap 'rm -f "$tmp"' EXIT

awk -v anchor="$anchor" '
	# The published page gets search and social preview tags; the in-app page does not need them.
	$0 == "  <title>Event Engine — User Manual</title>" {
		print
		site = "https://axis.mohome.net/Event-Engine-ACAP/"
		desc = "Every Event Engine trigger, condition, action and setting, explained."
		print "  <meta name=\"description\" content=\"" desc "\">"
		print "  <link rel=\"canonical\" href=\"" site "help.html\">"
		print "  <meta property=\"og:type\" content=\"website\">"
		print "  <meta property=\"og:url\" content=\"" site "help.html\">"
		print "  <meta property=\"og:title\" content=\"Event Engine — User Manual\">"
		print "  <meta property=\"og:description\" content=\"" desc "\">"
		print "  <meta property=\"og:image\" content=\"" site "og-help.jpg\">"
		print "  <meta property=\"og:image:type\" content=\"image/jpeg\">"
		print "  <meta property=\"og:image:width\" content=\"1200\">"
		print "  <meta property=\"og:image:height\" content=\"630\">"
		print "  <meta property=\"og:image:alt\" content=\"Event Engine user manual\">"
		print "  <meta name=\"twitter:card\" content=\"summary_large_image\">"
		print "  <meta name=\"twitter:image\" content=\"" site "og-help.jpg\">"
		next
	}
	$0 == anchor {
		print "      <a class=\"back-link\" href=\"use-cases.html\">Use Cases</a>"
		print "      <a class=\"back-link\" href=\"https://github.com/Mo3he/Event-Engine-ACAP\">← Back to Repo</a>"
		next
	}
	# swagger.html only exists on the device; the site links to the hosted API reference.
	{ gsub(/href="swagger\.html" target="_blank"/, "href=\"https://petstore.swagger.io/?url=https://raw.githubusercontent.com/Mo3he/Event-Engine-ACAP/main/app/html/openapi.json\" target=\"_blank\" rel=\"noopener\"") }
	{ print }
' "$src" >"$tmp"

if [ "$1" = "--check" ]; then
	if ! diff -u "$dst" "$tmp"; then
		echo >&2
		echo "sync-docs: docs/help.html is out of date with app/html/help.html" >&2
		echo "sync-docs: run tools/sync-docs.sh and commit the result" >&2
		exit 1
	fi
	echo "sync-docs: docs/help.html is up to date"
	exit 0
fi

cp "$tmp" "$dst"
echo "sync-docs: regenerated docs/help.html from app/html/help.html"
