#!/bin/bash
# Compiles and runs the android-free unit tests of the QUICKINPUT batch WITHOUT gradle (kotlin-compiler-embeddable + junit from the
# gradle cache; needs ~20 MB of /tmp, no build tree). Run from anywhere: tools/host-test/run-pure.sh
# Lists: tools/host-test/pure-sources.txt (main files) and pure-tests.txt (test files), paths relative to the repo root.
set -e
root="$(cd "$(dirname "$0")/../.." && pwd)"
g="${GRADLE_USER_HOME:-$HOME/.gradle}/caches/modules-2/files-2.1"
j() { find "$g/$1" -name "$2" ! -name '*sources*' | sort | tail -1; }
cp="$(j org.jetbrains.kotlin/kotlin-compiler-embeddable '*2.1.0.jar')"
for l in "org.jetbrains.kotlin/kotlin-stdlib *2.1.0.jar" "org.jetbrains.kotlin/kotlin-reflect *2.0.21.jar" "org.jetbrains.kotlin/kotlin-script-runtime *2.1.0.jar" \
         "org.jetbrains.kotlin/kotlin-daemon-embeddable *2.1.0.jar" "org.jetbrains.intellij.deps/trove4j *.jar" "org.jetbrains/annotations *13.0.jar" \
         "org.jetbrains.kotlinx/kotlinx-coroutines-core-jvm *1.6.4.jar"; do cp="$cp:$(j ${l% *} "${l#* }")"; done
junit="$(j junit/junit '*4.13.2.jar'):$(j org.hamcrest/hamcrest-core '*1.3.jar')"
stdlib="$(j org.jetbrains.kotlin/kotlin-stdlib '*2.1.0.jar')"
out="$(mktemp -d "${TMPDIR:-/tmp}/qi-host.XXXXXX")"
trap 'rm -rf "$out"' EXIT
cd "$root"
srcs=$(grep -v '^#' tools/host-test/pure-sources.txt | grep . || true)
tests=$(grep -v '^#' tools/host-test/pure-tests.txt | grep .)
java -cp "$cp" org.jetbrains.kotlin.cli.jvm.K2JVMCompiler -no-stdlib -no-reflect -nowarn -cp "$stdlib:$junit" -d "$out" $srcs $tests
classes=$(for t in $tests; do b=$(basename "$t" .kt); p=$(grep -m1 '^package ' "$t" | sed 's/package //'); echo "$p.$b"; done)
cd app   # the asset tests read src/main/assets relative to the module dir, as gradle does
java -cp "$out:$stdlib:$junit" org.junit.runner.JUnitCore $classes
