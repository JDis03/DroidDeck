#!/usr/bin/env bash
# Nexus: compila, instala y prueba la app en el teléfono. Sin argumentos muestra un menú.
set -uo pipefail

repo_root=$(CDPATH= cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)
package=${DROIDDECK_PACKAGE:-io.github.jdis03.nexus}
home_dir=${NEXUS_HOME:-"${HOME}/Nexus"}
apks_dir=${home_dir}/apks
tunnel_file=${home_dir}/tunel
keep_apks=3
bridge_client=${repo_root}/app/build/vkbridge-client
dxvk_dir=${repo_root}/app/build/dxvk-mali
built_apk=${repo_root}/app/build/outputs/apk/debug/app-debug.apk

key_dir=${NEXUS_KEY_DIR:-"${HOME}/nexus-llave"}
launcher=${NEXUS_FOREVERPLUS_EXE:-${repo_root}/private/foreverplus/ForeverPlus-Mali.exe}

export ANDROID_HOME=${ANDROID_HOME:-"${HOME}/Android/Sdk"}
[[ -n "${JAVA_HOME:-}" || ! -d /opt/android-studio/jbr ]] || export JAVA_HOME=/opt/android-studio/jbr
adb=${ADB:-$(command -v adb || echo "${ANDROID_HOME}/platform-tools/adb")}

say() { printf '\n==> %s\n' "$*"; }
fail() { printf '\nERROR: %s\n' "$*" >&2; return 1; }

usage() {
    cat <<EOF
Uso: tools/nexus.sh [orden]

  instalar      compila lo que hay en esta carpeta, lo instala y abre Nexus
  actualizar    baja lo que subió el otro agente (git pull) y luego instala
  compilar      solo compila; no necesita el teléfono
  versiones     lista los APK guardados
  volver [N]    instala el APK guardado número N (sin N: pregunta)
  abrir         abre Nexus en el teléfono
  registros     baja los registros de la última partida
  captura       guarda una captura de la pantalla
  estado        teléfono, vía (cable, wifi o túnel), versión instalada y rama
  tunel [DIR]   guarda la dirección del túnel, por ejemplo 127.0.0.1:15555
  launcher      busca llaves y datos personales dentro del launcher Forever Plus
  publicar      prepara el APK para otras personas, firmado con tu llave; no sube nada

Busca el teléfono solo: primero lo que adb ya tiene conectado, después el wifi
de esta red y por último el túnel. El túnel tiene que estar abierto.
ANDROID_SERIAL elige un teléfono concreto; NEXUS_TUNNEL, otro túnel esta vez.

Los APK, registros y capturas quedan en ${home_dir}
Instalar no borra datos: la sesión, el juego y los ajustes se conservan.
EOF
}

saved_tunnel() { cat "${tunnel_file}" 2>/dev/null; }

find_phone() {
    local found model route
    found=$(python3 "${repo_root}/tools/nexus_phone.py" --adb "${adb}" --tunnel "${NEXUS_TUNNEL:-$(saved_tunnel)}" </dev/null) || return 1
    IFS=$'\t' read -r serial model route <<<"${found}"
    echo "Teléfono:   ${model}, por ${route} (${serial})"
}

on_phone() { "${adb}" -s "${serial}" "$@"; }

# Installing kills the running session, so an open game blocks it.
no_game_running() {
    local processes
    processes=$(on_phone shell ps -A -o ARGS) || { fail "El teléfono no respondió."; return 1; }
    if grep -qiE '(^|[/\\])(gamescope|wineserver|Wow[A-Za-z0-9_-]*\.exe)' <<<"${processes}"; then
        fail "Hay una partida abierta en el teléfono. Ciérrala y repite: instalar ahora la cortaría."
    fi
}

# The Linux half of MaliBridge, from the same source as the server Gradle builds: the prepared runtime may hold an older one.
# Same image as build_local.sh; NEXUS_ARM_CC names a local cross compiler instead.
build_bridge_client() {
    rm -rf -- "${bridge_client}"
    if [[ -n "${NEXUS_ARM_CC:-}" ]]; then
        "${repo_root}/tools/malibridge/build-client.sh" "${bridge_client}" "${NEXUS_ARM_CC}"
        return
    fi
    . "${repo_root}/tools/docker_platform.sh"
    mkdir -p "${bridge_client}" && python3 "${repo_root}/tools/docker_preflight.py" "${DROIDDECK_BUILD_IMAGE}" &&
        docker run --rm --platform "${docker_platform}" --user "$(id -u):$(id -g)" -v "${repo_root}:/src" -w /src \
            "${DROIDDECK_BUILD_IMAGE}" tools/malibridge/build-client.sh app/build/vkbridge-client
}

# Unpacks the DXVK for Mali that dxvk-mali.env pins into dxvk_dir. Only a file with the pinned sha256 is used.
unpack_dxvk() {
    local archive cached
    . "${repo_root}/tools/linuxfs/dxvk-mali.env" || return 1
    archive=${home_dir}/${DXVK_MALI_ASSET}
    cached=${DROIDDECK_BUILD_CACHE:-"${HOME}/.cache/droiddeck-build"}/${DXVK_MALI_SHA256}-${DXVK_MALI_ASSET}
    if [[ ! -f "${archive}" ]]; then
        archive=${cached}
        [[ -f "${cached}" ]] || { mkdir -p "$(dirname "${cached}")" && "${repo_root}/tools/fetch.sh" \
                "https://github.com/JDis03/dxvk/releases/download/${DXVK_MALI_VERSION}/${DXVK_MALI_ASSET}" "${cached}.part" &&
                mv "${cached}.part" "${cached}"; } ||
            { fail "No pude bajar DXVK ${DXVK_MALI_VERSION}. Guarda ${DXVK_MALI_ASSET} en ${home_dir} y repite."; return 1; }
    fi
    sha256sum --check --status <<<"${DXVK_MALI_SHA256}  ${archive}" ||
        { fail "${archive} no es el DXVK esperado (su sha256 no coincide). Bórralo y repite."; return 1; }
    rm -rf -- "${dxvk_dir}" && mkdir -p "${dxvk_dir}" &&
        tar -xzf "${archive}" -C "${dxvk_dir}" --strip-components=1 arm64x/{d3d8,d3d9,d3d10core,d3d11,dxgi}.dll ||
        { fail "No pude extraer ${archive}."; return 1; }
    echo "DXVK:       ${DXVK_MALI_VERSION}"
}

compile() {
    local asset=${repo_root}/app/src/main/assets/foreverplus/ForeverPlus-Mali.exe
    if [[ -f "${launcher}" ]]; then
        cmp -s "${launcher}" "${asset}" || install -D -m644 "${launcher}" "${asset}" || return 1
    else
        echo "Aviso: no está ${launcher}."
    fi
    [[ -f "${asset}" ]] || echo "Aviso: este APK no llevará el launcher de WoW Forever+."
    mkdir -p "${home_dir}" || return 1
    unpack_dxvk || return 1
    say "Compilando (no muestra avance; detalle en ${home_dir}/compilacion.log)"
    . "${repo_root}/tools/malibridge/release.env" || return 1
    echo "Puente:     MaliBridge ${MALIBRIDGE_VERSION}"
    if ! build_bridge_client >"${home_dir}/compilacion.log" 2>&1; then
        tail -20 "${home_dir}/compilacion.log" >&2
        fail "No pude compilar la parte de Linux de MaliBridge. Necesita Docker abierto, igual que tools/build_local.sh."
        return 1
    fi
    # The runtime prepared on this PC is reused: build_local.sh deletes it and stops at the gamescope pin mismatch.
    if (cd "${repo_root}" && ./gradlew --console=plain -PskipRust=true -PallowStaleRuntime=true -PvkbridgeClientDir="${bridge_client}" -PdxvkMaliDir="${dxvk_dir}" :app:assembleDebug) >>"${home_dir}/compilacion.log" 2>&1; then
        return 0
    fi
    grep -E '^e: |What went wrong|^> |error:|FAILED' "${home_dir}/compilacion.log" | tail -20 >&2
    return 1
}

store_apk() {
    local commit dirty=
    commit=$(git -C "${repo_root}" rev-parse --short HEAD)
    [[ -z "$(git -C "${repo_root}" status --porcelain --untracked-files=no)" ]] || dirty=-modificado
    stored=${apks_dir}/nexus-$(date +%Y%m%d-%H%M)-${commit}${dirty}.apk
    mkdir -p "${apks_dir}" && cp "${built_apk}" "${stored}"
}

saved_apks() { ls -1t "${apks_dir}"/nexus-*.apk 2>/dev/null; }

prune_apks() {
    local current old
    current=$(cat "${apks_dir}/.instalado" 2>/dev/null)
    saved_apks | tail -n +$((keep_apks + 1)) | while IFS= read -r old; do
        [[ "$(basename "${old}")" == "${current}" ]] || rm -f -- "${old}"
    done
}

build_tools_dir() {
    local found
    found=$(find "${ANDROID_HOME}/build-tools" -mindepth 1 -maxdepth 1 -type d 2>/dev/null | sort -V | tail -1)
    [[ -x "${found}/apksigner" ]] || { fail "Falta build-tools en ${ANDROID_HOME}."; return 1; }
    echo "${found}"
}

# A phone with a published Nexus refuses the test key from then on, so the test build is signed with the owner's key for it.
install_owner_signed() {
    local build_tools signed=${home_dir}/firmado.apk result
    [[ -s "${key_dir}/nexus-release.p12" ]] || return 1
    say "Este teléfono ya tiene un Nexus publicado: firmo este APK con tu llave"
    build_tools=$(build_tools_dir) && BUILD_TOOLS=${build_tools} "${repo_root}/tools/release/sign-nexus.sh" "$1" "${signed}" || return 1
    on_phone install -r -d --no-incremental "${signed}"; result=$?
    rm -f -- "${signed}"
    return "${result}"
}

install_apk() {
    local apk=$1 answer
    no_game_running || return 1
    say "Instalando $(basename "${apk}")"
    # -d: the APKs saved before nexus-release.txt have a lower versionCode, and volver installs them too.
    if ! answer=$(on_phone install -r -d --no-incremental "${apk}" 2>&1); then
        printf '%s\n' "${answer}" >&2
        [[ "${answer}" == *INSTALL_FAILED_UPDATE_INCOMPATIBLE* ]] && install_owner_signed "${apk}"
    fi || { fail "El teléfono rechazó la instalación. No desinstales Nexus: perderías el juego y los ajustes."; return 1; }
    basename "${apk}" >"${apks_dir}/.instalado"
    prune_apks
    open_app
}

open_app() {
    on_phone shell am start -n "${package}/com.droiddeck.launcher.MainActivity" >/dev/null && say "Nexus abierto en el teléfono"
}

cmd_compilar() {
    compile || { fail "No compiló. El teléfono sigue con la versión anterior."; return 1; }
    store_apk || return 1
    say "Listo: ${stored}"
}

cmd_instalar() {
    find_phone && no_game_running && cmd_compilar && install_apk "${stored}"
}

cmd_actualizar() {
    find_phone && no_game_running || return 1
    say "Bajando los cambios"
    git -C "${repo_root}" pull --ff-only ||
        { fail "No pude bajar los cambios (hay cambios locales que chocan o commits sin subir). No se tocó nada."; return 1; }
    git -C "${repo_root}" submodule update --init --recursive || return 1
    git -C "${repo_root}" log --oneline -5
    # The pull may have replaced this script.
    exec "${repo_root}/tools/nexus.sh" instalar
}

cmd_versiones() {
    local current n=0 apk mark
    current=$(cat "${apks_dir}/.instalado" 2>/dev/null)
    while IFS= read -r apk; do
        n=$((n + 1)); mark=
        [[ "$(basename "${apk}")" != "${current}" ]] || mark="  <- instalada"
        printf '%3d) %s%s\n' "${n}" "$(basename "${apk}")" "${mark}"
    done < <(saved_apks)
    [[ ${n} -gt 0 ]] || { fail "Todavía no hay APK guardados."; return 1; }
}

cmd_volver() {
    local number=${1:-} apk
    if [[ -z "${number}" ]]; then
        cmd_versiones || return 1
        read -rp "Número a instalar: " number || return 1
    fi
    [[ "${number}" =~ ^[1-9][0-9]*$ ]] || { fail "Escribe un número de la lista."; return 1; }
    apk=$(saved_apks | sed -n "${number}p")
    [[ -n "${apk}" ]] || { fail "No hay un APK número ${number}."; return 1; }
    find_phone && install_apk "${apk}"
}

cmd_abrir() { find_phone && open_app; }

cmd_registros() {
    local session target
    find_phone || return 1
    session=$(on_phone shell run-as "${package}" ls -t files/logs | tr -d '\r' | grep -E '^[0-9]{4}-[0-9]{2}-[0-9]{2}-[0-9]+' | head -1)
    [[ -n "${session}" ]] || { fail "No hay partidas registradas."; return 1; }
    target=${home_dir}/registros
    mkdir -p "${target}"
    on_phone exec-out run-as "${package}" tar -cf - -C files/logs "${session}" | tar -xf - -C "${target}" ||
        { fail "No pude bajar los registros."; return 1; }
    say "Registros en ${target}/${session}"
}

cmd_captura() {
    local target
    find_phone || return 1
    target=${home_dir}/capturas/$(date +%Y%m%d-%H%M%S).png
    mkdir -p "$(dirname "${target}")"
    on_phone exec-out screencap -p >"${target}" && [[ -s "${target}" ]] || { rm -f "${target}"; fail "No pude hacer la captura."; return 1; }
    say "Captura en ${target}"
}

cmd_estado() {
    echo "Rama:       $(git -C "${repo_root}" log -1 --format='%h %s')"
    git -C "${repo_root}" status -sb | head -1
    find_phone || return 1
    echo "Instalada:  $(on_phone shell dumpsys package "${package}" | tr -d '\r' | sed -n 's/^ *lastUpdateTime=//p' | head -1)"
    echo "Último APK: $(cat "${apks_dir}/.instalado" 2>/dev/null || echo 'ninguno instalado con esta herramienta')"
}

cmd_tunel() {
    local address=${1:-}
    if [[ -z "${address}" ]]; then
        echo "Túnel guardado: $(saved_tunnel || echo ninguno)"
        read -rp "Dirección nueva (Enter para dejarlo igual): " address || return 0
        [[ -n "${address}" ]] || return 0
    fi
    [[ "${address}" =~ ^[A-Za-z0-9._-]+:[1-9][0-9]{0,4}$ && ${address##*:} -le 65535 ]] ||
        { fail "Escribe la dirección con su puerto, por ejemplo 127.0.0.1:15555"; return 1; }
    mkdir -p "${home_dir}" && printf '%s\n' "${address}" >"${tunnel_file}" && say "Túnel guardado: ${address}"
}

has_launcher() { [[ -f "${launcher}" ]] || fail "No está el launcher (${launcher}). Nexus se publica siempre con él."; }

check_launcher() {
    say "Revisando el launcher $(sha256sum "${launcher}" | cut -c1-12), del $(date -r "${launcher}" '+%Y-%m-%d %H:%M')"
    python3 "${repo_root}/tools/release/nexus_release.py" launcher "${launcher}" "$@" && echo "Sin llaves ni datos personales a la vista${1:+, o ya revisados por ti}."
}

cmd_launcher() {
    has_launcher || return 1
    check_launcher || fail "Cualquiera podría leer eso en el APK publicado. Quítalo del launcher y compílalo de nuevo."
}

# The APK for other people comes from a clean copy of a commit that is on GitHub, so the source of every APK is public. The
# only thing added from this PC is the ForeverPlus launcher. It is signed and checked here. Nothing is uploaded.
cmd_publicar() {
    local reviewed=
    [[ "${1:-}" != --launcher-revisado ]] || reviewed=--reviewed
    local tag commit build_tools ndk copy=${home_dir}/publicar/codigo log=${home_dir}/publicar/compilacion.log out apk
    tag=$(python3 "${repo_root}/tools/release/nexus_release.py" tag) || return 1
    commit=$(git -C "${repo_root}" rev-parse HEAD) || return 1
    git -C "${repo_root}" cat-file -e "${commit}:keystore/nexus-signer.sha256" 2>/dev/null ||
        { fail "Nexus no tiene llave propia todavía. Créala una sola vez con tools/release/make-nexus-key.sh y haz commit de keystore/nexus-signer.sha256."; return 1; }
    [[ -s "${key_dir}/nexus-release.p12" ]] ||
        { fail "La llave de Nexus no está en ${key_dir}. Cópiala ahí desde tu respaldo."; return 1; }
    [[ -z "$(git -C "${repo_root}" status --porcelain --untracked-files=no --ignore-submodules=dirty)" ]] ||
        { fail "Hay cambios sin commit. Lo que se publica sale de un commit subido a GitHub."; return 1; }
    git -C "${repo_root}" fetch --quiet origin || { fail "No pude consultar GitHub."; return 1; }
    [[ -n "$(git -C "${repo_root}" branch -r --contains "${commit}")" ]] ||
        { fail "El commit ${commit:0:9} no está en GitHub. Súbelo primero: la licencia obliga a publicar el código de cada APK."; return 1; }
    [[ -z "$(git -C "${repo_root}" ls-remote --tags origin "refs/tags/${tag}")" ]] ||
        { fail "Nexus ${tag} ya existe en GitHub. Sube el número en tools/release/nexus-release.txt."; return 1; }
    build_tools=$(build_tools_dir) || return 1
    has_launcher || return 1
    check_launcher ${reviewed:+"${reviewed}"} ||
        { fail "Cualquiera podría leer eso en el APK. Quítalo del launcher. Si no es una llave y no te importa: tools/nexus.sh publicar --launcher-revisado"; return 1; }
    # The NDK of every Nexus tested so far, app/build.gradle's default; build_local.sh alone would take CI's.
    ndk=$(grep -oE "'[0-9]+\.[0-9]+\.[0-9]{6,}'" "${repo_root}/app/build.gradle" | head -1 | tr -d "'")

    mkdir -p "${home_dir}/publicar" || return 1
    git -C "${repo_root}" worktree prune
    if [[ -e "${copy}/.git" ]]; then git -C "${copy}" checkout --quiet --detach "${commit}"
    else git -C "${repo_root}" worktree add --quiet --detach "${copy}" "${commit}"; fi ||
        { fail "No pude preparar la copia limpia en ${copy}."; return 1; }
    git -C "${copy}" submodule --quiet update --init --recursive || { fail "No pude bajar los submódulos."; return 1; }
    say "Revisando que lo que Nexus descarga siga publicado"
    python3 "${copy}/tools/release/check_catalog_pins.py" --online ||
        { fail "Una instalación nueva no podría bajar todo lo que necesita."; return 1; }

    say "Compilando Nexus ${tag} desde cero (tarda; detalle en ${log})"
    if ! (cd "${copy}" && env -u DROIDDECK_APPLICATION_ID -u DROIDDECK_APP_ID_SUFFIX -u DROIDDECK_UPDATES_REPO \
            NEXUS_FOREVERPLUS_EXE="$(realpath "${launcher}")" DROIDDECK_BUILD_VARIANT=release DROIDDECK_APP_UPDATES=1 DROIDDECK_SKIP_RUST=1 \
            DROIDDECK_NDK_VERSION="${ndk}" tools/build_local.sh) >"${log}" 2>&1; then
        tail -20 "${log}" >&2
        fail "No compiló. No hay nada que publicar."
        return 1
    fi

    out=${home_dir}/publicar/${tag}
    apk=${out}/Nexus-${tag}.apk
    BUILD_TOOLS=${build_tools} "${copy}/tools/release/sign-nexus.sh" "${copy}/app/build/outputs/apk/release/app-release.apk" "${apk}" || return 1
    if ! python3 "${copy}/tools/release/nexus_release.py" check "${apk}" --commit "${commit}" --launcher "${launcher}" --build-tools "${build_tools}" ||
            ! python3 "${copy}/tools/release/check_pack_pins.py" "${apk}" "${copy}/app/build/packs" --published; then
        rm -f -- "${apk}"
        fail "Este APK no se puede publicar, así que lo borré."
        return 1
    fi
    (cd "${out}" && sha256sum "Nexus-${tag}.apk" >"Nexus-${tag}.apk.sha256") || return 1
    say "Nexus ${tag} está listo y no se subió nada: ${apk}"
    cat <<EOF

Pruébalo antes en un teléfono sin Nexus:
  adb install "${apk}"

Publicarlo lo deja a la vista de todos, y les llega solo a quienes ya tengan Nexus. Escribe las novedades en notas.md y:
  gh release create ${tag} -R JDis03/DroidDeck --target ${commit} --title "Nexus ${tag}" --notes-file notas.md --latest \\
    "${apk}" "${apk}.sha256"
EOF
}

menu() {
    local choice
    PS3=$'\nElige un número: '
    select choice in instalar actualizar volver abrir registros captura estado tunel salir; do
        case "${choice}" in
            '') echo "Número no válido." ;;
            salir) return 0 ;;
            *) "cmd_${choice}" ;;
        esac
    done
}

main() {
    case "${1:-menu}" in
        instalar|actualizar|compilar|versiones|volver|abrir|registros|captura|estado|tunel|launcher|publicar) local order=$1; shift; "cmd_${order}" "$@" ;;
        menu) menu ;;
        -h|--help|ayuda) usage ;;
        *) usage >&2; return 2 ;;
    esac
}

main "$@"
exit
