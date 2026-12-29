#!/bin/sh
# Checks that files can be created and changed over sshfs (issue #3).
#   sshfs -p 2222 -o uid=$(id -u),gid=$(id -g) switch@<console>:/ ~/switch2 && tools/test-sshfs.sh ~/switch2
d=${1:?usage: test-sshfs.sh <mounted folder>}/sshfs-test
mkdir "$d" || exit 1
f=$d/a.txt; n=0
# The pause lets virus scanners and previews on this PC finish with the last file:
# the console refuses to change a file that anything still has open.
t() { sleep 0.5; name=$1; shift; if "$@"; then echo "ok    $name"; else echo "FAIL  $name"; n=$((n + 1)); fi; }
is() { [ "$(cat "$f")" = "$1" ]; }
sh_() { sh -c "$1" sh "$f" "$d"; }

t create     sh_ 'echo one > "$1"'
t read       is one
t modify     sh_ 'echo two > "$1"'
t read       is two
t append     sh_ 'echo three >> "$1"'
t read       is "two
three"
t truncate   truncate -s 3 "$f"
t read       is two
t touch      touch "$f" "$d/new"
t chmod      chmod 644 "$f"
t copy       cp -p "$f" "$d/copy"
t replace    sh_ 'echo four > "$1.part" && sleep 0.5 && mv -f "$1.part" "$1"'
t read       is four
t big        sh_ 'head -c 5000000 /dev/urandom > "$2/big" && cp "$2/big" "$2/big2" && cmp "$2/big" "$2/big2"'
t size-while-open sh_ 'exec 3> "$1"; printf 12345 >&3; [ "$(stat -c %s "$1")" = 5 ]'
t no-leftovers sh_ '[ -z "$(ls -a "$2" | grep -e sshd-old -e part)" ]'
t delete     rm -r "$d"
[ "$n" = 0 ]
