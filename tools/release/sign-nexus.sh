#!/usr/bin/env bash
# Signs a Nexus APK with the owner's key (make-nexus-key.sh): sign-nexus.sh <in.apk> <out.apk>
#
# The APK also names the test key every earlier Nexus was signed with, so a phone that has one updates without losing the
# game. That key is public (keystore/testkey.p12), so it keeps no other right: an APK signed with it cannot replace this one.
# Android 9 is the first that checks this, so the APK carries no signature older versions accept (v1, v2).
set -euo pipefail

here=$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "${here}/../.." && pwd)
die() { echo "ERROR: $*" >&2; exit 1; }
[[ $# -eq 2 ]] || die "uso: sign-nexus.sh <entrada.apk> <salida.apk>"
in=$1 out=$2
key_dir=${NEXUS_KEY_DIR:-"${HOME}/nexus-llave"}
store=${key_dir}/nexus-release.p12
signer=${NEXUS_SIGNER_FILE:-"${repo}/keystore/nexus-signer.sha256"}
package=io.github.jdis03.nexus
: "${BUILD_TOOLS:?BUILD_TOOLS debe apuntar a la carpeta build-tools del SDK de Android}"
export TESTKEY_PASSWORD=android
testkey=${repo}/keystore/testkey.p12
testkey_sha256=a40da80a59d170caa950cf15c18c454d47a39b26989d8b640ecd745ba71bf5dc

[[ -s "${store}" && -s "${key_dir}/password.txt" ]] || die "No está la llave de Nexus en ${key_dir}. Créala con tools/release/make-nexus-key.sh"
expected=$(tr -d ' \n' <"${signer}" 2>/dev/null) || die "Falta ${signer}, que crea tools/release/make-nexus-key.sh"
[[ "${expected}" =~ ^[0-9a-f]{64}$ ]] || die "${signer} no contiene una huella."
found=$("${BUILD_TOOLS}/aapt" dump badging "${in}" 2>/dev/null | sed -n "s/^package: name='\([^']*\)'.*/\1/p")
[[ "${found}" == "${package}" ]] || die "${in} es de '${found}', no de ${package}."

work=$(mktemp -d)
trap 'rm -rf -- "${work}"' EXIT
old=(--ks "${testkey}" --ks-type PKCS12 --ks-pass env:TESTKEY_PASSWORD --ks-key-alias testkey --key-pass env:TESTKEY_PASSWORD)
new=(--ks "${store}" --ks-type PKCS12 --ks-pass "file:${key_dir}/password.txt" --ks-key-alias nexus)

"${BUILD_TOOLS}/apksigner" rotate --out "${work}/lineage" \
    --old-signer "${old[@]}" --set-installed-data true --set-shared-uid false --set-permission false --set-rollback false --set-auth false \
    --new-signer "${new[@]}"
"${BUILD_TOOLS}/zipalign" -p -f 4 "${in}" "${work}/aligned.apk"
"${BUILD_TOOLS}/apksigner" sign "${old[@]}" --next-signer "${new[@]}" \
    --lineage "${work}/lineage" --min-sdk-version 28 --rotation-min-sdk-version 28 \
    --v1-signing-enabled false --v2-signing-enabled false --v3-signing-enabled true --v4-signing-enabled false \
    --out "${work}/signed.apk" "${work}/aligned.apk"

certificates=$("${BUILD_TOOLS}/apksigner" verify --min-sdk-version 28 --verbose --print-certs "${work}/signed.apk") ||
    die "El APK firmado no pasa la verificación."
signers=$(sed -n 's/^.*Signer.* certificate SHA-256 digest: //p' <<<"${certificates}" | sort -u)
[[ "${signers}" == "${expected}" ]] || die "El APK quedó firmado por '${signers}', no por la llave registrada (${expected})."
for scheme in 'v1 scheme (JAR signing): false' 'v2 scheme (APK Signature Scheme v2): false' 'v3 scheme (APK Signature Scheme v3): true'; do
    grep -qF "Verified using ${scheme}" <<<"${certificates}" || die "Firma inesperada: no es '${scheme}'."
done
! unzip -Z1 "${work}/signed.apk" | grep -qE '^META-INF/[^/]*\.(SF|RSA|DSA|EC)$' || die "El APK conserva la firma vieja (META-INF)."
lineage=$("${BUILD_TOOLS}/apksigner" lineage --in "${work}/signed.apk" --print-certs)
first=$(awk '/^Signer #1 in lineage/ { s = 1 } /^Signer #2 in lineage/ { s = 0 } s' <<<"${lineage}")
grep -qF "certificate SHA-256 digest: ${testkey_sha256}" <<<"${first}" || die "El APK no nombra la llave de prueba: el Nexus ya instalado no se actualizaría."
for right in 'installed data capability *: true' 'shared UID capability *: false' 'permission capability *: false' \
        'rollback capability *: false' 'auth capability *: false'; do
    grep -q "Has ${right}" <<<"${first}" || die "La llave de prueba quedó con otros permisos (${right})."
done
mkdir -p -- "$(dirname -- "${out}")"
mv -- "${work}/signed.apk" "${out}"
echo "Firmado con la llave de Nexus: ${out}"
