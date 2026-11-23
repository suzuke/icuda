#!/usr/bin/env python3
"""Exercise icudad and its helper with private mock sockets and only child processes we start."""
import os, pathlib, signal, socket, struct, subprocess, sys, tempfile, time

build = pathlib.Path(sys.argv[1]).resolve()
root = pathlib.Path(tempfile.mkdtemp(prefix='icuda-cold-test.', dir='/tmp'))
checks = fails = 0

def check(ok, name):
    global checks, fails
    checks += 1
    if not ok:
        fails += 1
        print('FAIL:', name, flush=True)

def wait_for(predicate, seconds=10):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if predicate(): return True
        time.sleep(.02)
    return False

def read(path):
    try: return path.read_text(errors='replace')
    except FileNotFoundError: return ''

def connect(path):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(10)
    s.connect(str(path))
    return s

def rpc(s):
    s.sendall(struct.pack('<BIIQQQ', 3, 0, 0, 4, 2, 0))
    data = b''
    while len(data) < 17:
        part = s.recv(17 - len(data))
        if not part: raise RuntimeError('short reply')
        data += part
    status, a, b = struct.unpack('<BQQ', data)
    if status:
        message = b''
        while len(message) < a:
            part = s.recv(a-len(message))
            if not part: break
            message += part
        return status, message.decode(errors='replace')
    return status, a

def mmio_write(s, offset, value):
    s.sendall(struct.pack('<BIIQQQ', 7, 0, 0, offset, 4, 0) + struct.pack('<I', value))

def stop(p):
    if not p: return
    if p.poll() is None:
        p.terminate()
        try: p.wait(timeout=8)
        except subprocess.TimeoutExpired:
            p.kill(); p.wait(timeout=8)

def case(mode):
    d = root / mode; d.mkdir()
    upstream, listen, ilog, mlog = d/'up.sock', d/'owner.sock', d/'owner.log', d/'mock.log'
    env = os.environ.copy()
    env.update(MOCK_TG_TRACE='1', ICUDAD_UP_TIMEOUT_MS='2000', ICUDAD_DRAIN_MS='1000',
               ICUDAD_CLEAR_MS='1000', ICUDAD_COLD_MS='1200', COLD_FAKE_MODE='hang' if mode == 'start_term' else mode)
    env['MOCK_TG_COLD_RESET'] = '1'
    if mode == 'stuck': env['MOCK_TG_COLD_STUCK_ONCE'] = '1'
    if mode == 'pre_stuck': env['MOCK_TG_COLD_PRE_STUCK_ONCE'] = '1'
    ip = mp = None
    with mlog.open('w') as mo, ilog.open('w') as io:
        try:
            mp = subprocess.Popen([str(build/'mock_tg'), '--listen', str(upstream)], stdout=mo, stderr=subprocess.STDOUT, env=env)
            if not wait_for(upstream.exists): raise RuntimeError('mock did not start')
            args = [str(build/'icudad'), '--listen', str(listen), '--upstream', str(upstream)]
            real_helper = mode in ('cold', 'resident', 'stuck', 'pre_stuck', 'start_resident')
            at_start = mode.startswith('start_')
            if at_start: args += ['--confirm-start']
            if mode not in ('off', 'start_off'): args += ['--cold-helper', str(build/('icuda-cold' if real_helper else 'cold-fake'))]
            if mode == 'start_resident':
                # leave the mock card with firmware resident before icudad exists: a direct client on the mock, then gone
                direct = connect(upstream)
                for addr, value in [(0, 0x170000a1), (0xa00, 0x17000000), (0x118128, 1), (0x118234, 0xff), (0x1fa828, 0x1234)]:
                    mmio_write(direct, addr, value)
                check(rpc(direct)[0] == 0, mode+': mock registers preset')
                direct.close()
            ip = subprocess.Popen(args, stdout=io, stderr=subprocess.STDOUT, env=env)
            if not wait_for(listen.exists): raise RuntimeError('icudad did not start')
            if at_start:
                # The helper runs once at start (with --confirm-start), before any client, and only with the flag.
                confirmed = wait_for(lambda: 'upstream session 1 confirmed' in read(ilog))
                check(confirmed, mode+': start confirm')
                if mode == 'start_off':
                    time.sleep(.5)
                    check('cold helper' not in read(ilog), 'start_off: no helper at start without the flag')
                    return
                if mode == 'start_term':
                    check(wait_for(lambda: 'cold-fake: wrote bus master on' in read(ilog)), 'start_term: helper running at start')
                    ip.terminate()
                    check(wait_for(lambda: ip.poll() is not None), 'start_term: exits in time')
                    log = read(ilog)
                    helper = log.find('cold-fake: wrote bus master on')
                    check(ip.returncode == 0 and 0 <= helper < log.find('bus master off and read back', helper), 'start_term: a stop during the start helper exits 0 only after a verified clear')
                    check('client 1 connected' not in log, 'start_term: no client was served')
                    return
                done = wait_for(lambda: 'teardown of the cold helper done' in read(ilog))
                check(done, mode+': start helper teardown completed')
                log = read(ilog)
                conf = log.find('upstream session 1 confirmed')
                start = log.find('started on its private session')
                end = log.find('teardown of the cold helper done')
                clear_after = log.find('clear: PCI_COMMAND read', start)
                check(0 <= conf < start < clear_after < end and 'client 1 connected' not in log[:end], mode+': helper ran once at start, after the confirm, before any client, clear verified after it')
                check(log.count('started on its private session') == 1, mode+': exactly one helper at start')
                if mode == 'start_resident':
                    check('resetting without booting GSP-RM' in log[start:end] and 'cold helper exited 0: card reported cold' in log, 'start_resident: resident firmware reset at start')
                    check('bus master on' not in log[start:end], 'start_resident: helper never turns bus master on')
                nxt = connect(listen)
                status, cmd = rpc(nxt)
                check(status == 0 and not (cmd & 4), mode+': first client accepted with bus master off')
                nxt.close()
                check(wait_for(lambda: read(ilog).count('teardown of the cold helper done') == 2), mode+': helper also runs after that client')
                return
            client = connect(listen)
            check(rpc(client)[0] == 0, mode+': initial client served')
            if real_helper:
                for addr, value in [(0, 0x170000a1), (0xa00, 0x17000000), (0x118128, 1),
                                    (0x118234, 0xff), (0x1fa828, 0 if mode == 'cold' else 0x1234)]:
                    mmio_write(client, addr, value)
                check(rpc(client)[0] == 0, mode+': mock register writes fenced')
            if mode == 'term':
                ip.terminate()
                check(wait_for(lambda: ip.poll() is not None), 'term: supervisor exits in time')
                client.close()
                log = read(ilog)
                check(ip.returncode == 0, 'term: verified exit 0')
                helper = log.find('cold-fake: wrote bus master on')
                clear1 = log.find('bus master off')
                clear2 = log.find('bus master off', helper)
                check(0 <= clear1 < helper < clear2, 'term: helper runs between verified clears')
                check(log.count('started on its private session') == 1, 'term: no recursive helper')
                return
            started = time.monotonic()
            client.close()
            if mode == 'off':
                check(wait_for(lambda: 'teardown of client 1 done' in read(ilog)), 'off: teardown')
                check('cold helper' not in read(ilog), 'off: no helper')
                return
            marker = 'icuda-cold: firmware' if real_helper else 'cold-fake: wrote bus master on'
            helper_started = wait_for(lambda: marker in read(ilog))
            check(helper_started, mode+': helper ran as private client')
            if not helper_started: return
            if mode == 'hang':
                waiting = connect(listen)
                status, msg = rpc(waiting); waiting.close()
                check(status == 1 and 'cold helper' in msg, 'hang: waiting client told why')
            finished = wait_for(lambda: 'teardown of the cold helper done' in read(ilog))
            check(finished, mode+': helper teardown completed')
            if not finished: return
            log = read(ilog)
            start = log.find('started on its private session')
            first_clear = log.find('clear: PCI_COMMAND read')
            helper_write = log.find(marker)
            helper_clear = log.find('clear: PCI_COMMAND read', helper_write)
            helper_end = log.find('teardown of the cold helper done', helper_write)
            check(0 <= first_clear < start < helper_write < helper_clear < helper_end, mode+': clears verified on both sides of helper')
            check(log.count('started on its private session') == 1, mode+': no recursive helper')
            check(('failed or timed out' in log) == (mode in ('crash', 'hang', 'stuck', 'pre_stuck')), mode+': status logged')
            if real_helper:
                check(('resetting without booting GSP-RM' in log) == (mode != 'cold'), mode+': resident reset rule')
                check(('cold helper exited 0: card reported cold' in log) == (mode not in ('stuck', 'pre_stuck')), mode+': real helper status')
                if mode == 'stuck': check('memory decode or bus master not verified after the reset' in log, 'stuck: rejected failed command readback')
                if mode == 'pre_stuck': check('bus master not verified off before the reset' in log, 'pre_stuck: rejected failed command readback')
                check('bus master on' not in log[start:helper_end], mode+': helper never turns bus master on')
            if mode == 'hang':
                check('exceeded its hard deadline: SIGKILL' in log and '(signal 9)' in log, 'hang: SIGKILL confirmed by wait status')
                check(time.monotonic() - started < 3.5, 'hang: bounded completion')
            nxt = connect(listen)
            status, cmd = rpc(nxt)
            check(status == 0 and not (cmd & 4), mode+': next client accepted with bus master off')
            nxt.close()
            check(wait_for(lambda: read(ilog).count('teardown of the cold helper done') == 2), mode+': second helper completes')
        except Exception as e:
            check(False, mode+': '+repr(e))
        finally:
            stop(ip); stop(mp)

for mode in (sys.argv[2:] or ('off', 'ok', 'crash', 'hang', 'cold', 'resident', 'stuck', 'pre_stuck', 'term', 'start_ok', 'start_resident', 'start_off', 'start_term')): case(mode)
print('cold-integration: %d checks run, %d failed (logs in %s)' % (checks, fails, root), flush=True)
sys.exit(1 if fails or not checks else 0)
