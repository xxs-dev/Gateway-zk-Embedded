"""Real CCU subprocess, isolated loopback peer, and deterministic admission/commit barriers."""
import contextlib
import os
from pathlib import Path
import select
import socket
import subprocess
import threading
from concurrent.futures import ThreadPoolExecutor

from station_role_policy_test import DEPLOY, J, P, write


def checkpoint(path, phase):
    # Called only by the signed test witness adapter after its real SQLite check returns.
    with socket.socket(socket.AF_UNIX) as control:
        control.settimeout(20)
        control.connect(path)
        control.sendall(phase.encode() + b'\n')
        assert control.recv(1) == b'!'


def configure(f, port, temp):
    rt = f.home / 'config/runtime'
    cfg = P.load(DEPLOY.parent / 'config/runtime/devices/device_alarm_multi_slave_tcp_1_2.json')
    cfg['protocol']['tcp'].update(host='127.0.0.1', port=port)
    # Only a synthetic device_online point: collection has no physical Modbus request.
    # A connect observed by the peer must be the explicit first open, not a lucky poll.
    cfg['meters'] = cfg['meters'][:1]
    cfg['meters'][0]['points'] = cfg['meters'][0]['points'][:1]
    assert cfg['meters'][0]['points'][0]['read']['dataType'] == 'device_online'
    cfg['memoryStore'].update(sharedMemoryName='ccu_startup_probe', sqlitePath=str(temp / 'samples.db'))
    write(rt / 'devices/field.json', P.serial(cfg))
    f.m['runtimeSha256'] = P.tree(rt)


def exercise(f, j, peer, temp, watch, assert_quiet):
    j.lock = J.production_lock
    rt = f.home / 'config/runtime'
    device, app = rt / 'devices/field.json', rt / 'apps/field.json'
    cmd = [f.home / 'bin/ModbusRtu', '--config', device, '--app-config', app]
    def no_connect():
        assert not select.select([peer], [], [], 0)[0], 'unexpected field transport open'

    with contextlib.ExitStack() as cleanup:
        control = cleanup.enter_context(socket.socket(socket.AF_UNIX))
        control.bind(str(temp / 'first-open.sock'))
        control.listen()
        control.settimeout(8)
        def launch():
            proc = subprocess.Popen(cmd, cwd=temp, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            def stop():
                if proc.poll() is None:
                    proc.kill()
                proc.wait(5)
                proc.stdout.close()
                proc.stderr.close()
            cleanup.callback(stop)
            return proc

        def pause(proc, phase):
            try:
                conn = cleanup.enter_context(control.accept()[0])
            except socket.timeout:
                if proc.poll() is not None:
                    raise AssertionError(proc.stderr.read())
                raise
            conn.settimeout(5)
            with conn.makefile('rb') as inp:
                assert inp.readline().strip() == phase.encode()
            return conn

        # Same generation: an exclusive transaction may win before final admission, not
        # between the final check and actual open. No collector can run before first open.
        good = launch()
        handoff = pause(good, 'station-process')
        no_connect()
        with J.activation_fence(f.home, exclusive=True):
            pass
        handoff.sendall(b'!')
        checked = pause(good, 'station-field-check')
        try:
            with J.activation_fence(f.home, exclusive=True):
                raise AssertionError('commit admitted during first open')
        except BlockingIOError:
            pass
        no_connect()
        checked.sendall(b'!')
        peer.settimeout(8)
        transport = cleanup.enter_context(peer.accept()[0])
        assert select.select([good.stdout], [], [], 8)[0], 'startup did not finish'
        assert b'gateway daemon started' in good.stdout.readline(), good.stderr.read() if good.poll() is not None else b''
        with J.activation_fence(f.home, exclusive=True):  # released while service still running
            no_connect()  # exactly one accepted socket, no disposable probe connection
            transport.setblocking(False)
            try:
                data = transport.recv(1)
            except BlockingIOError:
                pass
            else:
                raise AssertionError(('unexpected physical request or closed startup socket', data))
        assert (Path('/dev/shm') / 'ccu_startup_probe').is_file(), 'positive queue attachment not observed'
        good.terminate()
        good.wait(8)

        # Two real drivers hold an unconsumed first-open handoff. Replay one during prepared,
        # and one after the same real commit has completed. Neither may even attach the queue.
        during = launch()
        first = pause(during, 'station-process')
        stale = launch()
        second = pause(stale, 'station-process')
        prepared, resume = threading.Event(), threading.Event()
        def health(units, generation, wait):
            if wait:
                prepared.set()
                assert resume.wait(15), 'commit barrier timed out'
            return True, 'isolated test health'
        j.health = health
        owner = 'f' * 64
        permit = j.apply('preview', 'T', owner, 'first-open')['permit']
        def queue_snapshot():
            return {p.name: P.digest(p) for p in Path('/dev/shm').iterdir() if p.is_file()}
        initial = queue_snapshot()
        fd = watch('/dev/shm', 0x20 | 0x100 | 0x2)  # IN_OPEN, CREATE, MODIFY
        cleanup.callback(os.close, fd)
        with ThreadPoolExecutor(max_workers=1) as executor:
            committed = executor.submit(j.apply, 'commit', 'T', owner, 'first-open', permit, 'field startup race')
            try:
                assert prepared.wait(8)
                with j.db() as db:
                    assert j.pending(db) is not None
                first.sendall(b'!')
                assert during.wait(8) == 3 and b'transition in progress' in during.stderr.read()
                assert_quiet(fd)
                no_connect()
            finally:
                resume.set()
            assert committed.result(timeout=10)['state'] == 'healthy'
        second.sendall(b'!')
        assert stale.wait(8) == 3 and b'boot/generation changed' in stale.stderr.read()
        assert_quiet(fd)
        no_connect()
        assert queue_snapshot() == initial, 'queue bytes changed after denied field startup'
