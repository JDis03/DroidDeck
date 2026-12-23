#!/bin/bash
# tools/fexkey/vmkey.py on a loop built like The Witcher 3's vertex interleave (tools/fexkey/loop.c, llvm-mingw x86_64):
#   1 the shape check passes and a key is printed for the loop's range;
#   2 FEX's rule simulated: a bare module name puts 0 memory instructions off TSO (the planned W3 arm did nothing), the key
#     puts every load/store of the loop body off TSO;
#   3 a function without the loop fails the shape check (exit 2: another build's offsets);
#   4 a range that starts inside an instruction fails (exit 2).
# MINGW_CC (an llvm-mingw x86_64-w64-mingw32-clang) builds loop.exe; without it: SKIP. Prints "OK: ..." / "FAILED: ..." last.
cd "$(dirname "$0")"
cc=${MINGW_CC:-}
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
[ -x "$cc" ] || { echo "SKIP: no mingw clang ($cc)"; exit 0; }
"$cc" -O2 -fno-tree-vectorize -fno-slp-vectorize -o "$work/loop.exe" loop.c || { echo "FAILED: build"; exit 1; }
nm=$(dirname "$cc")/llvm-nm
sym() { "$nm" "$work/loop.exe" | awk -v s="$1" '$3==s{print $1}'; }
ib=0x140000000
il=$(( 0x$(sym interleave) - ib )); fl=$(( 0x$(sym flat) - ib )); mn=$(( 0x$(sym main) - ib ))
fails=0 steps=0
step() { steps=$((steps+1)); if [ "$1" = 0 ]; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails+1)); fi; }
o=$(python3 -I vmkey.py "$work/loop.exe" --range $(printf '%x-%x' $il $fl) --module loop.exe); rc=$?
key=$(grep '^KEY ' <<<"$o" | cut -c5-)
[ $rc = 0 ] && grep -q 'SHAPE w3 .*: ok' <<<"$o" && [[ "$key" == loop.exe\;$(printf '%x-%x' $il $fl)\;* ]]
step $? "shape ok, key '${key:0:60}...'"
sim=$(grep '^SIM' <<<"$o")
bare=$(grep -o 'bare module name [0-9]*' <<<"$sim" | grep -o '[0-9]*$'); kk=$(grep -o 'this key [0-9]* of [0-9]*' <<<"$sim")
got=$(cut -d' ' -f3 <<<"$kk"); all=$(cut -d' ' -f5 <<<"$kk")
st=$(grep -o '([0-9]* stores' <<<"$o" | tr -dc 0-9)
[ "$bare" = 0 ] && [ -n "$got" ] && [ "$got" -ge $((st + 10)) ] 2>/dev/null
step $? "FEX rule: bare module name $bare (want 0), the key $got of $all memory instructions off TSO (want >= the 10 stores + 10 loads)"
python3 -I vmkey.py "$work/loop.exe" --range $(printf '%x-%x' $fl $mn) >/dev/null; r3=$?
[ $r3 = 2 ]; step $? "a function without the loop: rc $r3 (want 2)"
python3 -I vmkey.py "$work/loop.exe" --range $(printf '%x-%x' $((il + 1)) $fl) >/dev/null; r4=$?
[ $r4 = 2 ]; step $? "a range inside an instruction: rc $r4 (want 2)"
[ $fails = 0 ] && echo "OK: $steps steps" || echo "FAILED: $fails of $steps steps"
[ $fails = 0 ]
