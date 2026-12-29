#!/usr/bin/env bash
# Makes the key that signs every published Nexus. Run it once, on the owner's own PC; nothing is uploaded.
# The key stays in NEXUS_KEY_DIR (~/nexus-llave). Only its public fingerprint goes into the repository.
set -euo pipefail

here=$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "${here}/../.." && pwd)
dir=${NEXUS_KEY_DIR:-"${HOME}/nexus-llave"}
signer=${NEXUS_SIGNER_FILE:-"${repo}/keystore/nexus-signer.sha256"}

die() { echo "ERROR: $*" >&2; exit 1; }
command -v keytool >/dev/null || die "Falta keytool. Viene con Java 17."
case "$(realpath -m -- "${dir}")/" in "$(realpath -- "${repo}")/"*) die "La llave no puede quedar dentro del repositorio." ;; esac
[[ ! -e "${dir}/nexus-release.p12" ]] || die "Ya hay una llave en ${dir}. Nexus usa siempre la misma: con otra, nadie recibiría más versiones."
[[ ! -e "${signer}" ]] || die "Nexus ya tiene una llave registrada en ${signer}. Usa esa misma."

umask 077
mkdir -p -- "${dir}"
NEXUS_STORE_PASSWORD=$(python3 -c 'import secrets; print(secrets.token_urlsafe(36))')
export NEXUS_STORE_PASSWORD
printf '%s\n' "${NEXUS_STORE_PASSWORD}" >"${dir}/password.txt"
# The certificate is public in every APK, so it carries no personal name.
keytool -genkeypair -keystore "${dir}/nexus-release.p12" -storetype PKCS12 -alias nexus -keyalg RSA -keysize 4096 \
    -sigalg SHA256withRSA -validity 10950 -dname "CN=Nexus" -storepass:env NEXUS_STORE_PASSWORD >/dev/null 2>&1 ||
    die "keytool no pudo crear la llave en ${dir}."
fingerprint=$(keytool -exportcert -keystore "${dir}/nexus-release.p12" -storepass:env NEXUS_STORE_PASSWORD -alias nexus 2>/dev/null |
    sha256sum | cut -d' ' -f1)
[[ "${fingerprint}" =~ ^[0-9a-f]{64}$ && "${fingerprint}" != e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855 ]] ||
    die "No pude leer la huella de la llave nueva."
(umask 022; printf '%s\n' "${fingerprint}" >"${signer}")

cat <<EOF

Llave de Nexus creada en ${dir}:
  nexus-release.p12   la llave
  password.txt        su contraseña

1. Copia la carpeta entera a dos lugares seguros, fuera de este PC. Si la pierdes, nadie podrá recibir otra versión de Nexus.
   Quien la tenga puede firmar versiones de Nexus, así que no la subas ni la mandes por chat.
2. Haz commit de keystore/nexus-signer.sha256. Es la huella pública y no permite firmar nada.

Huella (Google la pide al registrar la app):
  $(sed 's/../&:/g; s/:$//' <<<"${fingerprint^^}")
EOF
