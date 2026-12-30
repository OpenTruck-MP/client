#!/usr/bin/env python3
"""Offline test of the test input device (host/devtools.h). Loads the built plugin without the game and plays the game's part of
scs_input_init: players must not get the device, a test PC with `test_input = 1` must. Stdlib only, a second or two.

  python -I test/input_device_test.py [opentruck.dll]
"""
import ctypes as c
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
DLL = os.path.join(HERE, '..', 'build', 'client', 'Release', 'opentruck.dll')
LOG = c.WINFUNCTYPE(None, c.c_int32, c.c_char_p)


class Input(c.Structure):
    _fields_ = [('name', c.c_char_p), ('display_name', c.c_char_p), ('value_type', c.c_uint32)]


class Device(c.Structure):
    _fields_ = [('name', c.c_char_p), ('display_name', c.c_char_p), ('type', c.c_uint32), ('count', c.c_uint32),
                ('inputs', c.POINTER(Input))]  # the callbacks after it aren't needed here


REGISTER = c.WINFUNCTYPE(c.c_int32, c.POINTER(Device))


class Init(c.Structure):
    _fields_ = [('game_name', c.c_char_p), ('game_id', c.c_char_p), ('game_version', c.c_uint32), ('log', LOG),
                ('register_device', REGISTER)]


def load(dll):  # runs in its own process, prints the names the game would get
    names = []

    def register(device):
        d = device.contents
        names.extend(d.inputs[i].name.decode() for i in range(d.count))
        return 0

    init = Init(b'test', b'ats', 0x10000, LOG(lambda kind, text: None), REGISTER(register))
    result = c.WinDLL(dll).scs_input_init(c.c_uint32(0x10000), c.byref(init))
    print(result, *names, flush=True)
    os._exit(0)


def run(dll, config):
    with tempfile.TemporaryDirectory() as folder:
        os.mkdir(os.path.join(folder, 'opentruck'))
        if config is not None:
            with open(os.path.join(folder, 'opentruck', 'config.ini'), 'w') as f:
                f.write(config)
        out = subprocess.run([sys.executable, '-I', __file__, '--load', dll], env={**os.environ, 'LOCALAPPDATA': folder},
                             capture_output=True, text=True, timeout=30)
        words = out.stdout.split() or ['no answer: ' + out.stderr[-300:]]
        return words[0], words[1:]


if len(sys.argv) > 2 and sys.argv[1] == '--load':
    load(sys.argv[2])
dll = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else DLL)
fails = 0
for what, config, wanted in (('no config.ini', None, False), ('a normal config.ini', 'name = Tester\n', False),
                             ('test_input = 0', 'test_input = 0\n', False), ('a comment', '# test_input = 1\n', False),
                             ('test_input = 1', 'name = Tester\ntest_input = 1', True)):
    result, names = run(dll, config)
    ok = result == '0' and bool(names) == wanted and 'engineelect' not in names and (not wanted or 'steering' in names)
    fails += not ok
    print('PASS' if ok else 'FAIL', f'{what}: {len(names)} controls, result {result}')
print('all passed' if not fails else f'{fails} failed')
sys.exit(fails)
