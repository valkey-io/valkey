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
  # a directive continued with \ is read whole; an #elif naming TLS marks the rest of its block;
  # what's inside a /* */ comment is no directive
  git show "$1:$2" 2>/dev/null | awk '
    function code(x,   out, i) {
      out = ""
      while (x != "") {
        if (inc) { i = index(x, "*/"); if (!i) return out; x = substr(x, i + 2); inc = 0; out = out " " }
        else { i = index(x, "/*"); if (!i) return out x; out = out substr(x, 1, i - 1); x = substr(x, i + 2); inc = 1 }
      }
      return out
    }
    { c = code($0); if (l != "") { l = l " " c } else { l = c; first = NR } }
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
  # the whole name (git ends one that has a space with a tab)
  /^\+\+\+ / { f = ($0 == "+++ /dev/null") ? "/dev/null" : substr($0, 7); sub(/\t$/, "", f); next }
  /^--- /     { g = ($0 == "--- /dev/null") ? "/dev/null" : substr($0, 7); sub(/\t$/, "", g); next }
  /^@@/ {
    split($2, o, ","); split($3, p, ",")
    os = substr(o[1], 2); oc = (2 in o) ? o[2] : 1
    ps = substr(p[1], 2); pc = (2 in p) ? p[2] : 1
    for (i = 0; i < oc; i++) print "-\t" g "\t" os + i
    for (i = 0; i < pc; i++) print "+\t" f "\t" ps + i
    if (pc == 0) print "+\t" f "\t" ps
  }' <<< "$diff")

while IFS=$'\t' read -r side path _; do
  case $path in src/tls.c | src/tls.h) echo true; exit 0 ;; esac
done <<< "$changed"

for side in + -; do
  rev=$head; [ "$side" = - ] && rev=$base
  while read -r path; do
    [ -z "$path" ] || [ "$path" = /dev/null ] && continue
    # a path it can't read there (git quotes unusual names): can't tell
    git cat-file -e "$rev:$path" 2>/dev/null || { echo true; exit 0; }
    lines=$(guarded "$rev" "$path")
    [ -n "$lines" ] || continue
    if awk -F'\t' -v s="$side" -v p="$path" '$1 == s && $2 == p { print $3 }' <<< "$changed" \
         | grep -qxF -f <(echo "$lines"); then
      echo true; exit 0
    fi
  done < <(awk -F'\t' -v s="$side" '$1 == s { print $2 }' <<< "$changed" | sort -u)
done
echo false
