#!/bin/sh
# Run on Linux first, then in a mounted Windows project. Leave the interoperable
# names in place for inspection by PowerShell and Git for Windows.
set -eu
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
test ! -e makefile
printf lower > makefile
test "$(cat Makefile)" = build
test "$(cat makefile)" = lower
rm makefile
printf lower > lower
printf upper > LOWER
test "$(cat lower)" = lower
test "$(cat LOWER)" = upper
rm lower
test "$(cat LOWER)" = upper
rm LOWER
for name in 'a:b' 'CON' 'NUL.txt' 'x.' 'x ' 'bad?' 'a\b' '.vx~4142'; do
    printf value > "$name"
    test "$(cat "$name")" = value
    rm "$name"
done
printf case > case.txt
mv case.txt Case.txt
test "$(cat Case.txt)" = case
test ! -e case.txt
echo 'Guest filename tests passed'
