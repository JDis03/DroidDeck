#!/bin/bash
# Count ARMv8.1+ instructions per aarch64 ELF (executable sections only) with the NDK's llvm-objdump.
# Usage: scan_isa.sh <list-of-elf-paths> <root-dir> > table.tsv
set -u
OBJDUMP=$HOME/Android/Sdk/ndk/27.3.13750724/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-objdump
list=$1; root=$2
printf 'file\tinsns\tlse_cas\tlse_casp\tlse_swp\tlse_ldop\tlse_stop\tldapr_rcpc\tldapur_rcpc2\trdm\tdotprod\tpauth_nonhint\tother_v8x\n'
while read -r f; do
  timeout 1200 "$OBJDUMP" -d --no-show-raw-insn "$root/$f" 2>/dev/null |
  awk -v f="$f" -F'\t' '
    NF >= 2 && $1 ~ /^ *[0-9a-f]+: *$/ {
      m = $2; sub(/ .*/, "", m); n++
      if (m ~ /^cas(a|l|al)?(b|h)?$/) cas++
      else if (m ~ /^casp(a|l|al)?$/) casp++
      else if (m ~ /^swp(a|l|al)?(b|h)?$/) swp++
      else if (m ~ /^ld(add|clr|eor|set|smax|smin|umax|umin)(a|l|al)?(b|h)?$/) ldop++
      else if (m ~ /^st(add|clr|eor|set|smax|smin|umax|umin)(l)?(b|h)?$/) stop++
      else if (m ~ /^ldapr(b|h)?$/) ldapr++
      else if (m ~ /^(ldapur|stlur)(b|h|sb|sh|sw)?$/) ldapur++
      else if (m ~ /^sqrdml(a|s)h$/) rdm++
      else if (m ~ /^(s|u|us|su)dot$/) dot++
      else if (m ~ /^(ldraa|ldrab|braa|brab|blraa|blrab|braaz|brabz|blraaz|blrabz|retaa|retab|eretaa|eretab|pacga|pacia|pacib|pacda|pacdb|autia|autib|autda|autdb|xpaci|xpacd)$/) pac++
      else if (m ~ /^(cfinv|rmif|setf8|setf16|axflag|xaflag|frint32[xz]|frint64[xz]|sb|ldg|stg|irg|bfcvt|bfdot|bfmmla|bfmlal[bt]|smmla|ummla|usmmla|ld64b|st64b|cpy.*|set[pme].*|wfet|wfit)$/) oth++
      else if (m == "udf" || m == "<unknown>") {}
    }
    END { printf "%s\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\n", f, n, cas, casp, swp, ldop, stop, ldapr, ldapur, rdm, dot, pac, oth }'
done < "$list"
