from pathlib import Path
import subprocess
import tempfile
import unittest


SCRIPT = Path(__file__).resolve().parents[1] / 'linuxfs/overlay/usr/local/bin/droiddeck-session'


def function_source(name):
    source = SCRIPT.read_text()
    start = source.index('%s() {' % name)
    end = source.index('\n        }', start)
    return source[start:end + len('\n        }')]


def run_bash(script, env=None):
    return subprocess.run(['bash', '-c', script], capture_output=True, text=True, timeout=10, env=env)


def state_source():
    source = SCRIPT.read_text()
    start = source.index('        declare -A _dd_deaf=()')
    return source[start:source.index('        while kill -0', start)]


STATE = state_source()


class ClientZramFocusTest(unittest.TestCase):
    def test_the_hidden_epic_launcher_is_compressed_with_the_client(self):
        with tempfile.TemporaryDirectory() as tmp:
            proc = Path(tmp)

            def task(pid, argv, env=()):
                folder = proc / str(pid)
                folder.mkdir()
                (folder / 'cmdline').write_bytes(b''.join(arg.encode() + b'\0' for arg in argv))
                (folder / 'environ').write_bytes(b''.join(item.encode() + b'\0' for item in env))

            fex = '/s/FEX-Emu/usr/bin/FEX'
            task(5000010, ['/s/steamrtarm64/steam', '-gamepadui'])
            task(5000011, [fex, '/e/usr/bin/EpicGamesLauncher'], ['HOME=/root', 'DROIDDECK_EPIC_HIDDEN=1'])
            task(5000012, [fex, './/lib/webkit2gtk-4.1/WebKitWebProcess', '4'], ['DROIDDECK_EPIC_HIDDEN=1', 'LANG=C'])
            task(5000013, [fex, '/e/usr/bin/EpicGamesLauncher'], ['HOME=/root'])
            task(5000014, ['/e/WebKitWebProcess', '4'], ['DROIDDECK_EPIC_HIDDEN=1'])
            task(5000015, [fex, '/e/usr/bin/EpicGamesLauncher'], ['DROIDDECK_EPIC_HIDDEN=10'])
            task(5000016, ['/s/reaper', 'SteamLaunch', 'AppId=413150', '--', 'game'])
            source = function_source('dd_zram_scan').replace('/proc/[0-9]*', tmp + '/[0-9]*')
            result = run_bash(source + '\ndd_zram_scan\necho "${_dd_pids[*]}|${_dd_others[*]}|$_dd_game|$_dd_apps"')
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertEqual('', result.stderr)
        self.assertEqual('5000010 5000011 5000012|5000013 5000014 5000015|1| 413150', result.stdout.strip())

    def scan_fake(self, tasks):
        with tempfile.TemporaryDirectory() as tmp:
            for pid, argv in tasks:
                self.write_cmd(Path(tmp), pid, argv)
            source = function_source('dd_zram_scan').replace('/proc/[0-9]*', tmp + '/[0-9]*')
            return run_bash(source + '\ndd_zram_scan\necho "${_dd_pids[*]}|${_dd_others[*]}|$_dd_game"')

    def test_battlenet_is_compressed_with_the_client_while_one_of_its_games_runs(self):
        launcher = [
            (6000010, ['/s/steamrtarm64/steam', '-gamepadui']),
            (6000011, ['/s/reaper', 'SteamLaunch', 'AppId=2899116412', '--', 'droiddeck-battlenet']),
            (6000012, ['C:\\Program Files (x86)\\Battle.net\\Battle.net.exe', '--exec=launch S1']),
            (6000013, ['C:\\Program Files (x86)\\Battle.net\\Battle.net.15511\\Battle.net Helper.exe', '--type=renderer']),
            (6000014, ['C:\\ProgramData\\Battle.net\\Agent\\Agent.9324\\Agent.exe', '--internalclienttools']),
            (6000015, ['C:\\windows\\system32\\services.exe']),
            (6000016, ['C:\\windows\\system32\\winedevice.exe', '-uid']),
        ]
        game = [(6000017, ['S:\\Games\\StarCraft\\x86\\StarCraft.exe', '-launch', '-uid', 's1'])]
        before = self.scan_fake(launcher)
        during = self.scan_fake(launcher + game)
        for result in (before, during):
            self.assertEqual(0, result.returncode, result.stderr)
            self.assertEqual('', result.stderr)
        self.assertEqual('6000010|6000015 6000016 6000012 6000013 6000014|1', before.stdout.strip())
        self.assertEqual('6000010 6000012 6000013 6000014|6000015 6000016 6000017|1', during.stdout.strip())

    def test_a_game_without_a_battlenet_uid_leaves_battlenet_alone(self):
        result = self.scan_fake([
            (6000020, ['C:\\Program Files (x86)\\Battle.net\\Battle.net.exe']),
            (6000021, ['D:\\Games\\Other\\Game.exe', '-windowed']),
            (6000022, ['/usr/bin/wine', 'game.exe', '-uid']),
        ])
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertEqual('|6000021 6000022 6000020|0', result.stdout.strip())

    TICK = '''
dd_zram_scan() { _dd_game=$game _dd_pids=(10) _dd_others=() _dd_apps=" 413150"; }
dd_game_focused() { return $focus; }
dd_memory_read() { _dd_available=$((available * 1024)) _dd_mem_total=$((7168 * 1024)) _dd_floor=$((896 * 1024)); _dd_target=$((target * 1024)) _dd_swap_room=$((4096 * 1024)) _dd_saving=500 _dd_rate=0 _dd_psi=0; }
dd_zram_trim() { echo "trim:$NOW"; _dd_trimmed=$((64 * 1024)); }
dd_zram_usage() { _dd_swap=$((64 * 1024)); }
dd_session_others() { :; }
step() { :; }
kill() { echo "back:$NOW"; }
game=1 focus=0 available=1500 target=1600
run() { for NOW in $(seq "$1" "$2"); do dd_memory_tick; done; }
'''

    def tick(self, body):
        functions = '\n'.join(function_source(name) for name in (
            'dd_memory_need', 'dd_memory_relieve', 'dd_memory_note', 'dd_client_readback', 'dd_memory_tick'))
        with tempfile.TemporaryDirectory() as tmp:
            script = (functions + self.TICK + body).replace('/tmp/.dd-zram', tmp + '/ctl')
            result = run_bash(('NOW=0\nset -u\n' + STATE + script).replace('SECONDS', 'NOW'))
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertEqual('', result.stderr)
        return result.stdout.splitlines()

    def test_the_client_behind_a_game_is_trimmed_while_memory_is_short_of_the_target(self):
        self.assertEqual(['trim:0', 'trim:1', 'trim:2'], self.tick('run 0 2\navailable=1700; run 3 9\n'))

    def test_nothing_is_requested_while_the_app_holds_the_control_file(self):
        self.assertEqual(['trim:3'], self.tick(
            ': > /tmp/.dd-zram.hold; run 0 2\nrm /tmp/.dd-zram.hold; run 3 3\n'))

    def test_nothing_is_read_back_while_memory_is_still_needed(self):
        self.assertEqual(['trim:0'], self.tick(
            'run 0 0\ngame=0 available=4000; dd_memory_need() { _dd_need=1 _dd_hard=0 _dd_force=0; }\n'
            'dd_memory_relieve() { dd_memory_need; }; run 1 40\n'))

    def test_game_exit_reads_the_client_back_after_a_quiet_half_minute(self):
        self.assertEqual(['trim:0', 'back:30'], self.tick('run 0 0\ngame=0 available=4000; run 1 40\n'))

    def test_client_in_front_of_a_running_game_is_read_back_and_trimmed_again_later(self):
        self.assertEqual(['trim:0', 'back:30', 'trim:60'],
                         self.tick('run 0 0\nfocus=1 available=4000; run 1 44\nfocus=0 available=1500; run 45 60\n'))

    def test_a_short_look_at_the_client_keeps_it_compressed(self):
        self.assertEqual(['trim:0'], self.tick('run 0 0\navailable=4000; run 1 34\nfocus=1; run 35 38\nfocus=0; run 39 60\n'))

    def test_unknown_focus_keeps_the_client_compressed(self):
        self.assertEqual(['trim:0'], self.tick('run 0 0\nfocus=2 available=4000; run 1 60\n'))

    def test_client_in_front_waits_for_memory(self):
        self.assertEqual(['trim:0', 'back:50'], self.tick('run 0 0\nfocus=1 available=1800 target=896; run 1 49\navailable=2500; run 50 60\n'))

    def test_a_client_that_was_never_trimmed_reads_nothing_back(self):
        self.assertEqual([], self.tick('focus=1 available=4000; run 0 60\n'))

    # MaliBridge's 0.5.5 monitor (DD_ZRAM_PRESSURE unset); its memory read is dd_legacy_memory_read.
    def test_refocus_restarts_the_delay_and_game_exit_restores_a_packed_client(self):
        source = SCRIPT.read_text()
        start = source.index('          if [ "$_dd_game" = 1 ] && dd_game_focused; then')
        stop = source.index('          dd_watch_nap\n', start)
        body = source[start:stop]
        harness = '''
_dd_since=-1 _dd_since_apps= _dd_packed=-1 _dd_unpack=0 _dd_apps=" 413150"
_dd_pids=(123)
dd_game_focused() { [ "$focused" = 1 ]; }
dd_over_cap() { return 1; }
dd_client_can_pageout() { return 0; }
dd_client_can_readback() { return 0; }
dd_zram_send() { echo "send:$1"; }
''' + function_source('dd_zram_out') + '''
tick() {
  SECONDS=$1 _dd_game=$2 focused=$3
''' + body + '''
}
tick 0 1 1
tick 5 1 0
tick 30 1 1
echo "refocus:$_dd_packed"
tick 49 1 1
tick 50 1 1
tick 55 1 0
tick 60 0 0
'''
        result = run_bash(harness)
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertEqual('', result.stderr)
        self.assertEqual(['refocus:-1', 'send:2', 'send:0'], result.stdout.splitlines())

    def monitor_harness(self):
        source = SCRIPT.read_text()
        start = source.index('          dd_zram_scan\n          dd_legacy_memory_read\n')
        stop = source.index('          dd_watch_nap\n', start)
        return '''
_dd_since=-1 _dd_since_apps= _dd_packed=-1 _dd_measured=-1 _dd_unpack=0 _dd_capped=-1 _dd_backoff=30
_dd_apps=" 413150"
_dd_pids=(123)
step() { :; }
dd_zram_scan() { :; }
dd_legacy_memory_read() { :; }
dd_client_pressure() { :; }
dd_session_pressure() { :; }
dd_client_can_pageout() { return 0; }
dd_client_can_readback() { [ "${readback:-1}" = 1 ]; }
dd_game_focused() { [ "$focused" = 1 ]; }
dd_cap_due() { [ "$cap_due" = 1 ]; }
dd_over_cap() { if [ "${1:-}" = bridge ]; then [ "$over_cap" = 1 ] || [ "${server_over:-0}" = 1 ]; else [ "$over_cap" = 1 ]; fi; }
dd_server_note() { :; }
dd_zram_send() { echo "send:$1:$3"; }
''' + function_source('dd_zram_out') + '''
tick() {
  SECONDS=$1 _dd_game=$2 focused=$3 over_cap=$4 cap_due=$5
''' + source[start:stop] + '\n}\n'

    def test_client_toggle_still_disables_automatic_compression(self):
        result = run_bash(self.monitor_harness() + '''
DD_ZRAM_CLIENT=0
tick 0 1 1 0 0
tick 25 1 1 0 0
tick 30 0 0 0 0
''')
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertEqual('', result.stderr)
        self.assertEqual('', result.stdout)

    def test_a_new_game_restarts_the_compression_delay(self):
        result = run_bash(self.monitor_harness() + '''
tick 0 1 1 0 0
_dd_apps=" 413150 1245620"
tick 15 1 1 0 0
tick 20 1 1 0 0
echo "starting:$_dd_packed"
tick 34 1 1 0 0
tick 35 1 1 0 0
''')
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertEqual('', result.stderr)
        self.assertEqual(['starting:-1', 'send:2:client'], result.stdout.splitlines())

    def test_ram_cap_can_still_compress_an_unfocused_client(self):
        result = run_bash(self.monitor_harness() + '''
DD_ZRAM_CLIENT=0 DD_RAM_CAP_MB=1024
dd_zram_usage() { _dd_rss=$((768 * 1024)); }
tick 0 1 0 1 1
echo "cap:$_dd_packed:$_dd_since:$_dd_backoff"
tick 5 0 0 0 0
''')
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertEqual('', result.stderr)
        # In a game the client's page-out is the gentle one (2); the game's own processes get one pass (1).
        self.assertEqual(['send:2:client', 'send:1:session', 'cap:0:-1:60', 'send:0:client'], result.stdout.splitlines())

    def test_the_bridge_server_counts_for_the_client_but_the_game_is_not_paged_out_for_it(self):
        result = run_bash(self.monitor_harness() + '''
DD_ZRAM_CLIENT=0 DD_RAM_CAP_MB=1024 server_over=1
dd_zram_usage() { _dd_rss=$((768 * 1024)); }
tick 0 1 0 0 1
''')
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertEqual('', result.stderr)
        self.assertEqual(['send:2:client'], result.stdout.splitlines())

    def test_the_bridge_server_is_found_only_on_the_bridge(self):
        with tempfile.TemporaryDirectory() as tmp:
            proc = Path(tmp)
            for pid, argv in ((5000020, ['/data/app/x/lib/arm64/libvkbridge_server.so', '--socket', 's']),
                              (5000021, ['/s/steamrtarm64/steam'])):
                (proc / str(pid)).mkdir()
                (proc / str(pid) / 'cmdline').write_bytes(b''.join(a.encode() + b'\0' for a in argv))
            source = function_source('dd_zram_scan').replace('/proc/[0-9]*', tmp + '/[0-9]*')
            on = run_bash('DD_VKBRIDGE=1\n' + source + '\ndd_zram_scan\necho "${_dd_server[*]}|${_dd_pids[*]}|${_dd_others[*]}"')
            off = run_bash(source + '\ndd_zram_scan\necho "${_dd_server[*]}|${_dd_pids[*]}|${_dd_others[*]}"')
        self.assertEqual('', on.stderr)
        self.assertEqual('5000020|5000021|', on.stdout.strip())
        self.assertEqual('|5000021|', off.stdout.strip())

    def test_over_cap_adds_the_bridge_server_only_when_asked(self):
        source = function_source('dd_over_cap')
        result = run_bash('''
_dd_ram_cap=1000 _dd_pids=(1) _dd_session=(2) _dd_server=(3)
dd_session_others() { :; }
dd_zram_usage() { _dd_rss=$(( $# * 400 )); }
''' + source + '''
dd_over_cap bridge && echo bridge-over
dd_over_cap || echo guest-under
''')
        self.assertEqual('', result.stderr)
        self.assertEqual(['bridge-over', 'guest-under'], result.stdout.splitlines())

    def test_game_exit_defers_restore_until_the_session_is_under_the_ram_cap(self):
        result = run_bash(self.monitor_harness() + '''
tick 0 1 1 0 0
tick 20 1 1 0 0
tick 25 1 0 0 0
tick 30 0 0 1 0
echo "deferred:$_dd_unpack:$_dd_packed"
tick 35 0 0 0 0
echo "restored:$_dd_unpack"
''')
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertEqual('', result.stderr)
        self.assertEqual(['send:2:client', 'deferred:1:-1', 'send:0:client', 'restored:0'], result.stdout.splitlines())

    def test_game_exit_defers_readback_under_pressure_even_without_a_ram_cap(self):
        result = run_bash(self.monitor_harness() + """
tick 0 1 1 0 0
tick 20 1 1 0 0
readback=0
tick 25 0 0 0 0
echo "deferred:$_dd_unpack"
readback=1
tick 30 0 0 0 0
echo "restored:$_dd_unpack"
""")
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertEqual('', result.stderr)
        # MaliBridge build: the in-game page-out is our gentle level 2 (upstream sends 1); the deferral is upstream's.
        self.assertEqual(['send:2:client', 'deferred:1', 'send:0:client', 'restored:0'], result.stdout.splitlines())

    def test_scan_keeps_the_running_game_and_ignores_steams_own_reaper(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        root = Path(temp.name)
        self.write_cmd(root, 10, ['/usr/lib/steam/reaper', 'SteamLaunch', 'AppId=769', '--'])
        self.write_cmd(root, 20, ['/usr/bin/FEX', '/usr/lib/steam/reaper', 'SteamLaunch', 'AppId=1245620', '--'])
        self.write_cmd(root, 30, ['/home/deck/.local/share/Steam/steamrtarm64/steam'])
        self.write_cmd(root, 40, ['/usr/bin/wine', 'game.exe'])
        self.write_cmd(root, 50, ['/usr/bin/FEXInterpreter', '/usr/bin/steamwebhelper'])
        scan = function_source('dd_zram_scan').replace('for _d in /proc/[0-9]*', 'for _d in "$FAKE"/[0-9]*')
        result = run_bash('FAKE=%s\n%s\ndd_zram_scan\necho "game=$_dd_game"\necho "apps=${_dd_apps# }"\necho "pids=${_dd_pids[*]}"\necho "others=${_dd_others[*]}"' % (root, scan))
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertEqual(['game=1', 'apps=1245620', 'pids=30 50', 'others=40'], result.stdout.splitlines())

    def test_focus_must_be_the_running_game(self):
        focus = function_source('dd_game_focused')
        script = '''
%s
check() {
  DD_DESKTOP=$1 DD_LAUNCH_DIR=$2 _dd_apps=$3
  dd_game_focused
  echo $?
}
check "" "$dir" " 413150"
check "" "$dir" " 1245620"
printf '%%s\\n' '{"focusedApp": 999}' > "$dir/agent/focus.json"
check "" "$dir" " 413150"
printf '%%s\\n' '{"focusedApp": 769}' > "$dir/agent/focus.json"
check "" "$dir" " 413150"
printf '%%s\\n' '{"t": 2}' > "$dir/agent/focus.json"
check "" "$dir" " 413150"
rm -f "$dir/agent/focus.json"
check "" "$dir" " 413150"
check 1 "$dir" " 413150"
check "" "" " 413150"
''' % focus
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        launch = Path(temp.name)
        (launch / 'agent').mkdir()
        (launch / 'agent' / 'focus.json').write_text('{"t": 1, "focusedApp": 413150}\n')
        result = run_bash('dir=%s\n%s' % (launch, script))
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertEqual(['0', '1', '1', '1', '2', '2', '0', '0'], result.stdout.splitlines())

    @staticmethod
    def write_cmd(root, pid, args):
        proc = root / str(pid)
        proc.mkdir()
        (proc / 'cmdline').write_bytes(b'\0'.join(arg.encode() for arg in args) + b'\0')


class GentleSwitchTest(unittest.TestCase):
    def test_dd_zram_gentle_0_brings_back_the_single_pass(self):
        source = function_source('dd_zram_out')
        result = run_bash(source + """
_dd_game=1; dd_zram_out
_dd_game=0; dd_zram_out
DD_ZRAM_GENTLE=0 _dd_game=1; dd_zram_out
""")
        self.assertEqual('', result.stderr)
        self.assertEqual(['2', '1', '1'], result.stdout.split())


class GentlePassTest(unittest.TestCase):
    """dd_zram_gentle: SIGURG again every 0.2 s until each process's ack says done (zram.c mode 2)."""

    def run_gentle(self, script):
        with tempfile.TemporaryDirectory() as tmp:
            source = function_source('dd_zram_gentle').replace('/tmp/.dd-zram', tmp + '/ctl')
            harness = """
ctl=%s/ctl
printf '2 pass=1 cpus=0-3 frames=' > "$ctl"
sleep 30 & a=$!
sleep 30 & b=$!
signals=()
unset SECONDS; SECONDS=0  # a plain variable from here: only nap moves it (bash adds wall-clock seconds to the special one)
nap() { SECONDS=$((SECONDS + 1)); }
""" % tmp + source + script + """
builtin kill -9 $a $b 2>/dev/null
"""
            return run_bash(harness)

    def test_each_process_is_signalled_until_its_pass_is_done(self):
        result = self.run_gentle("""
kill() {
  [ "$1" = -URG ] || { builtin kill "$@"; return; }
  shift
  local p
  for p in "$@"; do
    signals+=("$p")
    n=0; for s in "${signals[@]}"; do [ "$s" = "$p" ] && n=$((n + 1)); done
    : > "$ctl.ack.$p"
    [ "$p" = "$a" ] && [ "$n" = 3 ] && echo "1 3 1 30" > "$ctl.ack.$p"
    [ "$p" = "$b" ] && [ "$n" = 5 ] && echo "1 5 0 50" > "$ctl.ack.$p"
  done
}
dd_zram_gentle $a $b
echo "${#signals[@]}|$_dd_gentle"
ls "$ctl".ack.* 2>/dev/null | wc -l
""")
        self.assertEqual('', result.stderr)
        lines = result.stdout.splitlines()
        self.assertEqual("8|in 5 s, 8 slices (80 ms of work, 1 ended early for the game's frames)", lines[0])
        self.assertEqual('0', lines[1].strip())  # the acks are cleared for the next pass

    def test_a_suspend_writing_its_own_pass_stops_the_loop(self):
        result = self.run_gentle("""
kill() {
  [ "$1" = -URG ] || { builtin kill "$@"; return; }
  shift
  for p in "$@"; do signals+=("$p"); : > "$ctl.ack.$p"; done
  printf 1 > "$ctl"
}
dd_zram_gentle $a $b
echo "${#signals[@]}|$_dd_gentle"
""")
        self.assertEqual('', result.stderr)
        self.assertEqual("2|in 1 s, 0 slices (0 ms of work, 0 ended early for the game's frames), 2 processes not finished "
                         "(they go on at the next pass)", result.stdout.strip())

    def test_the_loop_ends_after_two_minutes(self):
        result = self.run_gentle("""
kill() {
  [ "$1" = -URG ] || { builtin kill "$@"; return; }
  shift
  for p in "$@"; do signals+=("$p"); : > "$ctl.ack.$p"; done
}
dd_zram_gentle $a
echo "${#signals[@]}|$_dd_gentle"
""")
        self.assertEqual('', result.stderr)
        self.assertEqual("120|in 120 s, 0 slices (0 ms of work, 0 ended early for the game's frames), 1 processes not finished "
                         "(they go on at the next pass)", result.stdout.strip())


    def test_the_two_minutes_are_counted_by_nap_not_by_the_wall_clock(self):
        # A slow machine (the full suite under load) let a real second pass during the loop, and bash's
        # special SECONDS added it: 119 signals instead of 120. The first signal here takes 1.2 s of real time.
        result = self.run_gentle("""
kill() {
  [ "$1" = -URG ] || { builtin kill "$@"; return; }
  shift
  [ ${#signals[@]} -eq 0 ] && sleep 1.2
  for p in "$@"; do signals+=("$p"); : > "$ctl.ack.$p"; done
}
dd_zram_gentle $a
echo "${#signals[@]}|$_dd_gentle"
""")
        self.assertEqual('', result.stderr)
        self.assertTrue(result.stdout.strip().startswith('120|in 120 s,'), result.stdout)


if __name__ == '__main__':
    unittest.main()
