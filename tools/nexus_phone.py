#!/usr/bin/env python3
"""Find the phone for tools/nexus.sh: what adb already has, then this network, then the tunnel."""

from __future__ import annotations

import argparse
from collections import namedtuple
from concurrent.futures import ThreadPoolExecutor
import ipaddress
import os
from pathlib import Path
import re
import select
import socket
import struct
import subprocess
import sys
import time

from adb_device import DeviceResolutionError, _rank, _run, resolve_serial

WIFI_SERVICE = "_adb-tls-connect._tcp"
MDNS_GROUP = "224.0.0.251"
MDNS_PORT = 5353
PTR, SRV = 12, 33

PROBE_SECONDS = 5
# The adb server itself gives up on a silent address after 10 s.
CONNECT_SECONDS = 13
TUNNEL_SECONDS = 3
SETTLE_SECONDS = 3
SEARCH_ROUNDS = 3

Phone = namedtuple("Phone", "serial identity model")


class PhoneError(RuntimeError):
    pass


def _states(adb: str) -> dict[str, str]:
    result = _run(adb, "devices")
    if result.returncode != 0:
        raise PhoneError(f"adb no funciona: {result.stderr.strip() or 'adb devices falló'}")
    return dict(line.rsplit("\t", 1) for line in result.stdout.splitlines() if "\t" in line)


def _probe(adb: str, serial: str) -> Phone | None:
    script = "getprop ro.serialno; getprop ro.boot.serialno; getprop ro.product.model"
    try:
        result = _run(adb, "-s", serial, "shell", script, timeout=PROBE_SECONDS)
    except DeviceResolutionError:
        return None
    if result.returncode != 0:
        return None
    lines = [line.strip() for line in result.stdout.splitlines()] + [""] * 3
    identity = next((value for value in lines[:2]
                     if value and value.lower() not in {"unknown", "null", "0"}), None)
    return Phone(serial, identity or f"transport:{serial}", lines[2] or "modelo desconocido")


def _answering(adb: str, states: dict[str, str]) -> list[Phone]:
    ready = [serial for serial, state in states.items() if state == "device"]
    if not ready:
        return []
    with ThreadPoolExecutor(len(ready)) as pool:
        return [phone for phone in pool.map(lambda serial: _probe(adb, serial), ready) if phone]


def _pick(phones: list[Phone]) -> Phone | None:
    if len({phone.identity for phone in phones}) > 1:
        detail = "\n".join(f"  {phone.model}: ANDROID_SERIAL='{phone.serial}'" for phone in phones)
        raise PhoneError(f"Hay varios teléfonos conectados. Pon delante de la orden el que quieres:\n{detail}")
    return min(phones, key=lambda phone: _rank(phone.serial), default=None)


def _connect(adb: str, address: str) -> str:
    """Connect and return "device", "unauthorized" or "". adb exits 0 even when it fails."""
    if address in _states(adb):
        # adb answers "already connected" for a dead entry and does not retry it.
        _run(adb, "disconnect", address)
    try:
        _run(adb, "connect", address, timeout=CONNECT_SECONDS)
    except DeviceResolutionError:
        pass
    deadline = time.monotonic() + SETTLE_SECONDS
    while True:
        state = _states(adb).get(address, "")
        if state in ("device", "unauthorized"):
            return state
        if time.monotonic() >= deadline:
            break
        time.sleep(0.3)
    if state:
        # Left alone, adb lists the failed entry as offline and keeps retrying it.
        _run(adb, "disconnect", address)
    return ""


def _paired(name: str) -> bool:
    guid = re.sub(r" \(\d+\)$", "", name).encode()
    folders = [Path.home() / ".android"]
    if os.environ.get("ANDROID_USER_HOME"):
        folders.append(Path(os.environ["ANDROID_USER_HOME"]))
    for folder in folders:
        try:
            if guid in (folder / "adb_known_hosts.pb").read_bytes():
                return True
        except OSError:
            pass
    return False


def _adb_services(adb: str) -> dict[str, str]:
    try:
        result = _run(adb, "mdns", "services", timeout=PROBE_SECONDS)
    except DeviceResolutionError:
        return {}
    names = re.findall(rf"^(.+?)\s+{re.escape(WIFI_SERVICE)}\.?\s", result.stdout, re.MULTILINE)
    return {name: f"{name}.{WIFI_SERVICE}" for name in names}


def _encode_name(labels: list[bytes]) -> bytes:
    return b"".join(bytes([len(label)]) + label for label in labels) + b"\0"


def _read_name(packet: bytes, offset: int) -> tuple[list[bytes], int]:
    labels: list[bytes] = []
    end = None
    for _ in range(64):
        length = packet[offset]
        if length >= 0xC0:
            end = end or offset + 2
            offset = struct.unpack_from("!H", packet, offset)[0] & 0x3FFF
        elif length == 0:
            return labels, end or offset + 1
        else:
            labels.append(packet[offset + 1:offset + 1 + length])
            offset += 1 + length
    raise ValueError("name too long")


def parse_mdns(packet: bytes) -> tuple[set[bytes], dict[bytes, int]]:
    """Return the wireless debugging instances a response names and the port of each one it gives."""
    service = [label.encode() for label in WIFI_SERVICE.split(".")] + [b"local"]
    names: set[bytes] = set()
    ports: dict[bytes, int] = {}
    _, flags, questions, *records = struct.unpack_from("!6H", packet)
    if not flags & 0x8000:
        return names, ports
    offset = 12
    for _ in range(questions):
        offset = _read_name(packet, offset)[1] + 4
    for _ in range(sum(records)):
        owner, offset = _read_name(packet, offset)
        kind, _, ttl, size = struct.unpack_from("!HHIH", packet, offset)
        offset += 10
        if kind == PTR and ttl and owner == service:
            target = _read_name(packet, offset)[0]
            if target[1:] == service:
                names.add(target[0])
        elif kind == SRV and ttl and owner[1:] == service:
            ports[owner[0]] = struct.unpack_from("!H", packet, offset + 4)[0]
        offset += size
    return names, ports


def search_network(seconds: float = 1.0) -> dict[str, str]:
    """Ask this network for wireless debugging phones, for adb builds without mDNS (Arch's android-tools 37.0.0)."""
    service = [label.encode() for label in WIFI_SERVICE.split(".")] + [b"local"]
    found: dict[str, str] = {}
    interfaces = []
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as link:
        try:
            link.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            link.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
            link.bind(("", MDNS_PORT))
        except OSError:
            return found
        for index, _ in socket.if_nameindex():
            request = struct.pack("4s4si", socket.inet_aton(MDNS_GROUP), b"\0" * 4, index)
            try:
                link.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, request)
                interfaces.append(request)
            except OSError:
                pass

        def ask(labels: list[bytes], kind: int) -> None:
            question = struct.pack("!6H", 0, 0, 1, 0, 0, 0) + _encode_name(labels) + struct.pack("!2H", kind, 1)
            for request in interfaces:
                try:
                    link.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, request)
                    link.sendto(question, (MDNS_GROUP, MDNS_PORT))
                except OSError:
                    pass

        ask(service, PTR)
        asked: set[bytes] = set()
        deadline = time.monotonic() + seconds
        while (left := deadline - time.monotonic()) > 0:
            if not select.select([link], [], [], left)[0]:
                break
            packet, (host, _) = link.recvfrom(9000)
            try:
                names, ports = parse_mdns(packet)
            except (IndexError, ValueError, struct.error):
                continue
            for name, port in ports.items():
                found[name.decode(errors="replace")] = f"{host}:{port}"
            for name in names - ports.keys() - asked:
                asked.add(name)
                ask([name, *service], SRV)
    return found


def _try_wifi(adb: str, search) -> str:
    """Connect every paired phone this network announces. Return why it did not work, for the final message."""
    strangers = False
    for _ in range(SEARCH_ROUNDS):
        # adb's own name goes last so it wins: it stays valid when the phone changes port.
        services = {**search(), **_adb_services(adb)}
        paired = [address for name, address in services.items() if _paired(name)]
        strangers = strangers or len(paired) < len(services)
        if paired:
            states = [_connect(adb, address) for address in paired]
            if "unauthorized" in states:
                return "el teléfono está en esta red, pero falta aceptar el aviso de depuración en su pantalla."
            return "el teléfono está en esta red, pero no respondió. Apaga y enciende la depuración inalámbrica."
    if strangers:
        return "hay un teléfono en esta red que no está emparejado con este PC (se empareja una vez con adb pair)."
    return "ningún teléfono con la depuración inalámbrica activada en esta red."


def _try_tunnel(adb: str, tunnel: str) -> str:
    if not tunnel:
        return "no hay dirección guardada. Guárdala una vez con: tools/nexus.sh tunel <dirección:puerto>"
    host, _, port = tunnel.rpartition(":")
    try:
        socket.create_connection((host, int(port)), timeout=TUNNEL_SECONDS).close()
    except (OSError, OverflowError, ValueError):
        return f"no está abierto (nada responde en {tunnel}). Ábrelo y repite."
    state = _connect(adb, tunnel)
    if state == "device":
        return f"está abierto ({tunnel}), pero el teléfono dejó de responder."
    if state == "unauthorized":
        return f"está abierto ({tunnel}), pero falta aceptar el aviso de depuración en la pantalla del teléfono."
    return f"está abierto ({tunnel}), pero el teléfono no responde al otro lado."


def find_phone(adb: str, tunnel: str = "", search=search_network) -> Phone:
    chosen = os.environ.get("ADB_SERIAL") or os.environ.get("ANDROID_SERIAL")
    if chosen:
        try:
            serial = resolve_serial(adb, chosen)
        except DeviceResolutionError as exc:
            raise PhoneError(f"El teléfono que indicaste ({chosen}) no está conectado o no está autorizado.") from exc
        return _probe(adb, serial) or Phone(serial, serial, "modelo desconocido")

    states = _states(adb)
    phone = _pick(_answering(adb, states))
    if phone:
        return phone

    if states:
        reasons = {"unauthorized": "falta aceptar el aviso de depuración en su pantalla"}
        listed = "; ".join(f"{serial}, {reasons.get(state, 'no responde')}" for serial, state in states.items())
        tried = [f"Ya conectado: {listed}."]
    else:
        tried = ["Ya conectado: ninguno."]
    for label, attempt in (("Wifi", lambda: _try_wifi(adb, search)), ("Túnel", lambda: _try_tunnel(adb, tunnel))):
        print(f"Buscando el teléfono: {label.lower()}...", file=sys.stderr)
        reason = attempt()
        phone = _pick(_answering(adb, _states(adb)))
        if phone:
            return phone
        tried.append(f"{label}: {reason}")
    raise PhoneError("No encuentro el teléfono.\n" + "\n".join(f"  {line}" for line in tried))


def route(serial: str, tunnel: str = "") -> str:
    if serial == tunnel:
        return "túnel"
    if WIFI_SERVICE in serial:
        return "wifi"
    if serial.startswith("emulator-"):
        return "emulador"
    host, colon, _ = serial.rpartition(":")
    if not colon:
        return "cable USB"
    try:
        address = ipaddress.ip_address(host)
    except ValueError:
        return "túnel" if host == "localhost" else "red"
    if address.is_loopback:
        return "túnel"
    return "wifi" if address.is_private else "red"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--adb", default=os.environ.get("ADB", "adb"))
    parser.add_argument("--tunnel", default="", help="host:port that reaches the phone from another network")
    args = parser.parse_args()
    try:
        phone = find_phone(args.adb, args.tunnel)
    except (PhoneError, DeviceResolutionError) as exc:
        print(f"\nERROR: {exc}", file=sys.stderr)
        return 1
    print(phone.serial, phone.model, route(phone.serial, args.tunnel), sep="\t")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
