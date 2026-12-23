import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

TOOLS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOLS))
import nexus_phone
from nexus_phone import PhoneError, find_phone, parse_mdns, route

FAKE_ADB = '''#!{python}
import json, sys, time
path = {state!r}
state = json.load(open(path))
args = sys.argv[1:]
with open(path + ".calls", "a") as log:
    log.write(" ".join(args) + "\\n")
devices, code = state["devices"], 0
if args[0] == "devices":
    print("List of devices attached")
    for serial, device in devices.items():
        print(serial + "\\t" + device["state"])
elif args[0] == "connect":
    if args[1] in devices:
        print("already connected to " + args[1])
    elif args[1] in state["reachable"]:
        devices[args[1]] = state["reachable"][args[1]]
        print("connected to " + args[1])
    else:
        print("failed to connect to " + args[1])
elif args[0] == "disconnect":
    code = 0 if devices.pop(args[1], None) else 1
elif args[0] == "mdns":
    if state["services"] is None:
        print("adb: mdns is not supported by this version of adb.", file=sys.stderr)
        code = 1
    else:
        print("List of discovered mdns services")
        for name in state["services"]:
            print(name + "\\t_adb-tls-connect._tcp\\t192.168.1.20:40001")
elif args[0] == "-s":
    device = devices.get(args[1], {{"state": "missing"}})
    if device["state"] != "device":
        code = 1
    elif args[2] == "get-state":
        print("device")
    elif "ro.serialno" in args[-1]:
        if device.get("hangs"):
            time.sleep(30)
        print(device["id"] + "\\n" + device["id"] + "\\n" + device["model"])
if args[0] in ("connect", "disconnect"):
    json.dump(state, open(path, "w"))
sys.exit(code)
'''

MAIN = {'state': 'device', 'id': 'MAIN1', 'model': 'Principal'}
SECOND = {'state': 'device', 'id': 'SECOND2', 'model': 'Segundo'}
OFFLINE = {'state': 'offline'}
UNAUTHORIZED = {'state': 'unauthorized'}
HANGS = {**MAIN, 'hangs': True}
NAME = 'adb-MAIN1-AbCdEf'
WIFI = f'{NAME}._adb-tls-connect._tcp'


class FakeAdbCase(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.home = Path(directory.name)
        self.state = self.home / 'state.json'
        self.log = self.home / 'state.json.calls'
        self.adb = self.home / 'adb'
        self.adb.write_text(FAKE_ADB.format(python=sys.executable, state=str(self.state)))
        self.adb.chmod(0o755)
        self.setup_adb()
        self.pair(NAME)
        environment = {key: value for key, value in os.environ.items()
                       if key not in ('ADB_SERIAL', 'ANDROID_SERIAL', 'ANDROID_USER_HOME', 'NEXUS_TUNNEL')}
        environment['HOME'] = str(self.home)
        for patch in (mock.patch.dict(os.environ, environment, clear=True),
                      mock.patch.multiple(nexus_phone, PROBE_SECONDS=1, SETTLE_SECONDS=0),
                      mock.patch('sys.stderr')):
            patch.start()
            self.addCleanup(patch.stop)

    def setup_adb(self, devices=None, reachable=None, services=()):
        self.state.write_text(json.dumps({'devices': devices or {}, 'reachable': reachable or {},
                                          'services': services}))
        self.log.write_text('')

    def pair(self, *names):
        (self.home / '.android').mkdir(exist_ok=True)
        (self.home / '.android/adb_known_hosts.pb').write_bytes(b''.join(b'\n\x12' + name.encode() for name in names))

    def calls(self, verb):
        return [call for call in self.log.read_text().splitlines() if call.startswith(verb)]

    def listener(self):
        """A port on this PC that something holds open, as the tunnel does."""
        server = socket.create_server(('127.0.0.1', 0))
        self.addCleanup(server.close)
        return f'127.0.0.1:{server.getsockname()[1]}'

    def closed_port(self):
        with socket.create_server(('127.0.0.1', 0)) as server:
            return f'127.0.0.1:{server.getsockname()[1]}'

    def find(self, tunnel='', network=None):
        return find_phone(str(self.adb), tunnel, search=lambda: network or {})

    def failure(self, *args, **kwargs):
        with self.assertRaises(PhoneError) as caught:
            self.find(*args, **kwargs)
        return str(caught.exception)


class ConnectedTest(FakeAdbCase):
    def test_a_connected_phone_is_used_without_connecting_anything(self):
        for serial in ('USBSERIAL', WIFI, '192.168.1.20:5555', '127.0.0.1:15555'):
            self.setup_adb({serial: MAIN})
            self.assertEqual(self.find('127.0.0.1:15555')[::2], (serial, 'Principal'))
            self.assertEqual(self.calls('connect') + self.calls('mdns'), [])

    def test_one_phone_by_two_routes_is_one_phone_and_wifi_goes_first(self):
        self.setup_adb({'127.0.0.1:15555': MAIN, WIFI: MAIN})
        self.assertEqual(self.find('127.0.0.1:15555').serial, WIFI)

    def test_a_dead_route_does_not_beat_a_live_one(self):
        for dead in (HANGS, OFFLINE):
            self.setup_adb({WIFI: dead, '127.0.0.1:15555': MAIN})
            self.assertEqual(self.find('127.0.0.1:15555').serial, '127.0.0.1:15555')

    def test_two_phones_are_never_chosen_between(self):
        self.setup_adb({WIFI: MAIN, 'USBSERIAL': SECOND})
        message = self.failure()
        self.assertIn(f"Principal: ANDROID_SERIAL='{WIFI}'", message)
        self.assertIn("Segundo: ANDROID_SERIAL='USBSERIAL'", message)

    def test_android_serial_still_chooses_and_never_connects(self):
        self.setup_adb({WIFI: MAIN, 'USBSERIAL': SECOND})
        with mock.patch.dict(os.environ, ANDROID_SERIAL='USBSERIAL'):
            self.assertEqual(self.find().model, 'Segundo')
        with mock.patch.dict(os.environ, ANDROID_SERIAL='OTRO'):
            self.assertIn('OTRO', self.failure())
        self.assertEqual(self.calls('connect'), [])


class WifiTest(FakeAdbCase):
    def test_a_paired_phone_is_connected_by_name_before_the_tunnel(self):
        self.setup_adb(reachable={WIFI: MAIN}, services=[NAME])
        tunnel = self.listener()
        self.assertEqual(self.find(tunnel).serial, WIFI)
        self.assertEqual(self.calls('connect'), [f'connect {WIFI}'])

    def test_adb_without_mdns_uses_the_address_the_network_gives(self):
        self.setup_adb(reachable={'192.168.1.20:40001': MAIN}, services=None)
        self.assertEqual(self.find(network={NAME: '192.168.1.20:40001'}).serial, '192.168.1.20:40001')

    def test_a_dead_entry_is_dropped_before_connecting_again(self):
        self.setup_adb({WIFI: OFFLINE}, {WIFI: MAIN}, [NAME])
        self.assertEqual(self.find().serial, WIFI)
        self.assertEqual(self.calls('disconnect'), [f'disconnect {WIFI}'])

    def test_a_renamed_service_is_still_the_paired_phone(self):
        renamed = f'{NAME} (2)._adb-tls-connect._tcp'
        self.setup_adb(reachable={renamed: MAIN}, services=[f'{NAME} (2)'])
        self.assertEqual(self.find().serial, renamed)

    def test_a_phone_paired_with_another_pc_is_left_alone(self):
        self.setup_adb(services=['adb-OTHER-ZZZZZZ'])
        self.assertIn('no está emparejado', self.failure())
        self.assertEqual(self.calls('connect'), [])

    def test_two_paired_phones_on_this_network_are_never_chosen_between(self):
        self.pair(NAME, 'adb-SECOND2-AbCdEf')
        self.setup_adb(reachable={'10.0.0.1:1': MAIN, '10.0.0.2:2': SECOND}, services=None)
        self.assertIn('varios teléfonos', self.failure(
            network={NAME: '10.0.0.1:1', 'adb-SECOND2-AbCdEf': '10.0.0.2:2'}))

    def test_a_phone_that_does_not_answer_by_wifi_is_reached_by_the_tunnel(self):
        tunnel = self.listener()
        self.setup_adb(reachable={tunnel: MAIN}, services=[NAME])
        self.assertEqual(self.find(tunnel).serial, tunnel)


class TunnelTest(FakeAdbCase):
    def test_the_tunnel_is_the_last_resort(self):
        tunnel = self.listener()
        self.setup_adb(reachable={tunnel: MAIN})
        self.assertEqual(self.find(tunnel).serial, tunnel)

    def test_a_dead_tunnel_entry_is_replaced(self):
        tunnel = self.listener()
        for dead in (OFFLINE, HANGS):
            self.setup_adb({tunnel: dead}, {tunnel: MAIN})
            self.assertEqual(self.find(tunnel).model, 'Principal')

    def test_a_closed_tunnel_is_told_apart_and_adb_is_not_asked(self):
        self.assertIn('Túnel: no está abierto', self.failure(self.closed_port()))
        self.assertEqual(self.calls('connect'), [])

    def test_an_open_tunnel_without_the_phone_leaves_no_entry(self):
        tunnel = self.listener()
        self.setup_adb(reachable={tunnel: OFFLINE})
        self.assertIn('el teléfono no responde al otro lado', self.failure(tunnel))
        self.assertEqual(json.loads(self.state.read_text())['devices'], {})

    def test_an_unanswered_debugging_prompt_is_told_apart(self):
        tunnel = self.listener()
        self.setup_adb(reachable={tunnel: UNAUTHORIZED})
        self.assertIn('falta aceptar el aviso', self.failure(tunnel).split('Túnel:')[1])

    def test_nothing_saved_says_how_to_save_it(self):
        message = self.failure()
        self.assertIn('Ya conectado: ninguno', message)
        self.assertIn('ningún teléfono con la depuración inalámbrica', message)
        self.assertIn('tools/nexus.sh tunel', message)

    def test_a_bad_address_is_not_an_open_tunnel(self):
        for address in ('nada', '127.0.0.1:99999', '127.0.0.1:x'):
            self.assertIn('no está abierto', self.failure(address))


class RouteTest(unittest.TestCase):
    def test_names(self):
        for serial, name in {WIFI: 'wifi', '192.168.1.20:40001': 'wifi', 'USBSERIAL': 'cable USB',
                             'emulator-5554': 'emulador', '127.0.0.1:15555': 'túnel', 'localhost:15555': 'túnel',
                             '100.101.102.103:5555': 'red', 'mi.pc:5555': 'red'}.items():
            self.assertEqual(route(serial), name, serial)
        self.assertEqual(route('100.101.102.103:5555', '100.101.102.103:5555'), 'túnel')


def encoded(*labels):
    return b''.join(bytes([len(label)]) + label for label in labels)


class MdnsTest(unittest.TestCase):
    service = encoded(b'_adb-tls-connect', b'_tcp', b'local') + b'\0'

    def response(self, *records, flags=0x8400):
        body = b''.join(owner + struct.pack('!HHIH', kind, 0x8001, ttl, len(data)) + data
                        for owner, kind, ttl, data in records)
        return struct.pack('!6H', 0, flags, 0, len(records), 0, 0) + body

    def test_reads_the_port_through_compressed_names(self):
        instance = encoded(b'adb-X') + b'\xc0\x0c'
        packet = self.response((self.service, 12, 120, instance),
                               (instance, 33, 120, struct.pack('!3H', 0, 0, 40001) + encoded(b'Android') + b'\0'))
        self.assertEqual(parse_mdns(packet), ({b'adb-X'}, {b'adb-X': 40001}))

    def test_a_goodbye_a_question_and_another_service_are_ignored(self):
        instance = encoded(b'adb-X') + self.service
        other = encoded(b'_ipp', b'_tcp', b'local') + b'\0'
        self.assertEqual(parse_mdns(self.response((self.service, 12, 0, instance))), (set(), {}))
        self.assertEqual(parse_mdns(self.response((self.service, 12, 120, instance), flags=0)), (set(), {}))
        self.assertEqual(parse_mdns(self.response((other, 12, 120, encoded(b'p') + other))), (set(), {}))

    def test_damaged_packets_fail_in_a_known_way(self):
        good = self.response((self.service, 12, 120, encoded(b'adb-X') + b'\xc0\x0c'))
        loop = struct.pack('!6H', 0, 0x8400, 0, 1, 0, 0) + b'\xc0\x0c'
        for packet in [good[:size] for size in range(len(good))] + [loop]:
            with self.assertRaises((IndexError, ValueError, struct.error)):
                parse_mdns(packet)


class ScriptTest(FakeAdbCase):
    def run_script(self, *args, **environment):
        return subprocess.run([str(TOOLS / 'nexus.sh'), *args], capture_output=True, text=True, timeout=60,
                              stdin=subprocess.DEVNULL,
                              env={**os.environ, 'ADB': str(self.adb), 'NEXUS_HOME': str(self.home / 'Nexus'),
                                   **environment})

    def test_the_tunnel_is_saved_outside_the_repo_and_used(self):
        tunnel = self.listener()
        self.setup_adb({tunnel: MAIN})
        self.assertEqual(self.run_script('tunel', tunnel).returncode, 0)
        self.assertEqual((self.home / 'Nexus/tunel').read_text(), tunnel + '\n')
        self.assertIn(tunnel, self.run_script('tunel').stdout)
        self.assertIn(f'Principal, por túnel ({tunnel})', self.run_script('estado').stdout)

    def test_a_bad_tunnel_is_refused(self):
        for address in ('127.0.0.1', 'host:0', 'host:70000', 'a b:1', 'x:1;ls'):
            self.assertNotEqual(self.run_script('tunel', address).returncode, 0, address)
        self.assertFalse((self.home / 'Nexus/tunel').exists())

    def test_the_variable_wins_over_the_saved_tunnel(self):
        self.setup_adb({'mi.pc:5555': MAIN})
        self.run_script('tunel', '127.0.0.1:15555')
        self.assertIn('por túnel (mi.pc:5555)', self.run_script('estado', NEXUS_TUNNEL='mi.pc:5555').stdout)
        self.assertIn('por red (mi.pc:5555)', self.run_script('estado').stdout)

    def test_no_phone_stops_the_order(self):
        self.setup_adb({WIFI: MAIN, 'USBSERIAL': SECOND})
        result = self.run_script('abrir')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('varios teléfonos', result.stderr)
        self.assertEqual([call for call in self.calls('-s') if ' am start' in call], [])


if __name__ == '__main__':
    unittest.main()
