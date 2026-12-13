#!/bin/sh
# The native Linux oracle and the guest's private storage use Linux semantics.
# Shared directories use the host's actual lookup rules.
set -eu
mode=$1
mkdir 'Source Files'
printf guest > 'Source Files/说明.txt'
printf hello > README.md
printf build > Makefile
printf moved > Draft
mv Draft Final.txt
ln Final.txt 'Hard Link'
test "$(cat 'Hard Link')" = moved
rm 'Hard Link'
ln -s README.md 'Read Me'
test "$(cat 'Read Me')" = hello
rm 'Read Me'
case "$mode" in
    linux|sensitive)
        test ! -e makefile
        printf lower > makefile
        test "$(cat Makefile)" = build
        test "$(cat makefile)" = lower
        rm makefile
        ;;
    insensitive)
        test "$(cat makefile)" = build
        printf again > MAKEFILE
        test "$(cat Makefile)" = again
        test "$(cat 'source files/说明.TXT')" = guest
        if mkdir makefile 2>/dev/null; then exit 1; fi
        ;;
    *) exit 2 ;;
esac
for name in 'a:b' 'CON' 'NUL.txt' 'x.' 'x ' 'bad?' 'a\b'; do
    if [ "$mode" = linux ]; then
        printf value > "$name"
        test "$(cat "$name")" = value
        rm "$name"
    else
        if (printf value > "$name") 2>/dev/null; then exit 1; fi
        test ! -e "$name"
    fi
done
for name in '.vx~4142' '.vc~zz' '.vu~link' '.VU~x'; do
    printf literal > "$name"
    test "$(cat "$name")" = literal
    test ! -e AB
    ls -A | grep -Fx "$name" >/dev/null
    rm "$name"
done
echo "Guest filename tests passed ($mode)"
