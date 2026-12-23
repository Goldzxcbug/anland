# SPDX-License-Identifier: GPL-3.0-or-later
"""Run a real, private PipeWire graph with no hardware monitors."""
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess as sp
import sys
import tempfile
import time


def stop(proc):
    if proc and proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=2)
        except sp.TimeoutExpired:
            proc.kill()
            proc.wait()


def devices():
    deadline = time.monotonic() + 4
    while time.monotonic() < deadline:
        dump = sp.run(['pw-dump'], capture_output=True, timeout=2)
        if not dump.returncode:
            nodes = {}
            for item in json.loads(dump.stdout):
                props = item.get('info', {}).get('props', {})
                name = props.get('node.name')
                if item['type'] == 'PipeWire:Interface:Node' and name in (
                        'anland-speaker', 'anland-mic'):
                    assert name not in nodes
                    nodes[name] = props['object.serial']
            if len(nodes) == 2:
                return nodes
        time.sleep(.05)
    raise RuntimeError('PipeWire did not publish both Anland devices')


def run():
    # The C harness creates its own XDG_RUNTIME_DIR and points the host there.
    # Start the sound service *after* the first frame, like a user login.
    test = sp.Popen([*sys.argv[1:], '--audio'], stdin=sp.PIPE, stdout=sp.PIPE,
                    text=True)
    runtime = pw = policy = None
    try:
        for stage in (1, 2, 3):
            line = test.stdout.readline()
            if not line.startswith(f'audio {stage} '):
                raise RuntimeError(f'Expected audio stage {stage}, got {line!r}')
            path = Path(line.split()[2])
            if stage == 1:
                runtime = path
                os.environ['PIPEWIRE_RUNTIME_DIR'] = str(path)
            assert path == runtime
            if stage != 2:
                # Stage 3 tests daemon recovery on the existing audio channel.
                stop(policy)
                stop(pw)
                pw = sp.Popen(['pipewire'])
                for _ in range(100):
                    if (path / 'pipewire-0').is_socket():
                        break
                    time.sleep(.02)
                policy = sp.Popen(['wireplumber', '--profile=policy'])
                current = devices()
            elif devices() != current:
                raise RuntimeError('APK reconnect replaced the PipeWire devices')
            # pw-cat 1.6.12 returns 1 at the sample limit even on a complete
            # recording. Require the full byte count and the new stage's PCM.
            mic = sp.run(['pw-cat', '--record', '--raw', '--rate=48000',
                          '--channels=1', '--format=s16', '--sample-count=9600',
                          '--target=anland-mic', '-'], stdout=sp.PIPE, timeout=4)
            if mic.returncode not in (0, 1) or len(mic.stdout) != 19200:
                raise RuntimeError('Incomplete virtual microphone recording')
            samples = struct.iter_unpack('<h', mic.stdout)
            if sum(abs(v - stage * 1500) < 100 for v, in samples) < 512:
                raise RuntimeError('Missing synthetic microphone samples')
            samples = struct.pack('<hh', 3000 * stage, -2000 * stage) * 12000
            sp.run(['pw-cat', '--playback', '--raw', '--rate=48000', '--channels=2',
                    '--format=s16', '--target=anland-speaker', '-'],
                   input=samples, check=True, timeout=4)
            test.stdin.write(str(stage))
            test.stdin.flush()
        if test.wait(timeout=5):
            raise RuntimeError('Audio integration failed')
    finally:
        stop(test)
        stop(policy)
        stop(pw)
        if runtime and runtime.exists():
            for name in ('display', 'wayland-test', 'wayland-test.lock'):
                (runtime / name).unlink(missing_ok=True)
            runtime.rmdir()


if __name__ == '__main__':
    for program in ('pipewire', 'wireplumber', 'pw-cat', 'pw-dump', 'dbus-run-session'):
        if not shutil.which(program):
            print('SKIP missing', program)
            sys.exit(77)
    if '--profile' not in sp.check_output(['wireplumber', '--help'], text=True):
        print('SKIP requires the WirePlumber policy profile')
        sys.exit(77)
    options = sp.check_output(['pw-cat', '--help'], text=True)
    if '--raw' not in options or '--sample-count' not in options:
        print('SKIP requires pw-cat raw capture with a sample limit')
        sys.exit(77)
    if sys.argv[1] == '--private':
        del sys.argv[1]
        run()
    else:
        with tempfile.TemporaryDirectory(prefix='aw-sound-') as home:
            env = {k: os.environ[k] for k in ('PATH', 'LD_LIBRARY_PATH', 'ASAN_OPTIONS',
                                              'UBSAN_OPTIONS') if k in os.environ}
            # Don't change scheduling policy or mount the user's GVfs in a
            # throwaway session. No physical devices are part of this graph.
            env.update(HOME=home, XDG_RUNTIME_DIR=home, LANG='C.UTF-8',
                       GIO_USE_VFS='local', GSETTINGS_BACKEND='memory',
                       DISABLE_RTKIT='1')
            sys.exit(sp.call(['dbus-run-session', '--', sys.executable, __file__,
                              '--private', *sys.argv[1:]], env=env))
