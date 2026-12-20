#!/usr/bin/env bash
# Does a change touch code that only a TLS build compiles? Coverage is recorded without --tls, so
# it can't see that code: the TLS job then runs the whole suite.
#   tls_touched.sh <base rev> <head rev>    prints true or false; true when it can't tell
# True for a change to src/tls.[ch], or a changed (or deleted) line of a C file inside an #if block
# whose condition names USE_OPENSSL or BUILD_TLS (its #else branch included).
set -u
base=$1 head=$2
diff=$(git diff -U0 --no-color "$base" "$head" -- '*.c' '*.h') || { echo true; exit 0; }

# guarded <rev> <path>: the line numbers inside a TLS-conditional block, one per line
guarded() {
  # a directive continued with \ is read whole; an #elif naming TLS marks the rest of its block
  git show "$1:$2" 2>/dev/null | awk '
    { if (l != "") { l = l " " $0 } else { l = $0; first = NR } }
    l ~ /^[ \t]*#/ && /\\$/ { next }
    {
      if (l ~ /^[ \t]*#[ \t]*if/) { t = (n > 0 && s[n]) || (l ~ /USE_OPENSSL|BUILD_TLS/); s[++n] = t }
      else if (n > 0 && l ~ /^[ \t]*#[ \t]*elif/ && l ~ /USE_OPENSSL|BUILD_TLS/) s[n] = 1
      if (n > 0 && s[n]) for (i = first; i <= NR; i++) print i
      if (n > 0 && l ~ /^[ \t]*#[ \t]*endif/) n--
      l = ""
    }'
}

# the changed lines: "+ path line" in head, "- path line" in base (a pure deletion: the line it follows)
changed=$(awk '
  /^\+\+\+ / { f = ($2 == "/dev/null") ? $2 : substr($2, 3); next }
  /^--- /     { g = ($2 == "/dev/null") ? $2 : substr($2, 3); next }
  /^@@/ {
    split($2, o, ","); split($3, p, ",")
    os = substr(o[1], 2); oc = (2 in o) ? o[2] : 1
    ps = substr(p[1], 2); pc = (2 in p) ? p[2] : 1
    for (i = 0; i < oc; i++) print "-", g, os + i
    for (i = 0; i < pc; i++) print "+", f, ps + i
    if (pc == 0) print "+", f, ps
  }' <<< "$diff")

while read -r side path _; do
  case $path in src/tls.c | src/tls.h) echo true; exit 0 ;; esac
done <<< "$changed"

for side in + -; do
  rev=$head; [ "$side" = - ] && rev=$base
  while read -r path; do
    [ -z "$path" ] || [ "$path" = /dev/null ] && continue
    lines=$(guarded "$rev" "$path")
    [ -n "$lines" ] || continue
    if awk -v s="$side" -v p="$path" '$1 == s && $2 == p { print $3 }' <<< "$changed" \
         | grep -qxF -f <(echo "$lines"); then
      echo true; exit 0
    fi
  done < <(awk -v s="$side" '$1 == s { print $2 }' <<< "$changed" | sort -u)
done
echo false
