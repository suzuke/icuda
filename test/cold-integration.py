#!/usr/bin/env python3
"""Exercise icudad and its helper with private mock sockets and only child processes we start."""
import os, pathlib, shutil, signal, socket, struct, subprocess, sys, tempfile, time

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

def preset(upstream, wpr2, mode):
    direct = connect(upstream)
    for addr, value in [(0, 0x170000a1), (0xa00, 0x17000000), (0x118128, 1), (0x118234, 0xff), (0x1fa828, wpr2)]:
        mmio_write(direct, addr, value)
    check(rpc(direct)[0] == 0, mode+': mock registers preset')
    direct.close()

def refused(listen):
    s = connect(listen)
    try: status, msg = rpc(s)
    finally: s.close()
    return status == 1 and isinstance(msg, str) and ('confirm the card cold' in msg or 'cold helper' in msg)

def stop(p):
    if not p: return
    if p.poll() is None:
        p.terminate()
        try: p.wait(timeout=8)
        except subprocess.TimeoutExpired:
            p.kill(); p.wait(timeout=8)

REAL = ('cold', 'resident', 'stuck', 'pre_stuck', 'start_resident')
FAKE_FAIL = ('crash', 'signal', 'hang', 'nostart')
FAILING = FAKE_FAIL + ('stuck', 'pre_stuck')
FAKE_MODE = {'supervised': 'crash', 'start_term': 'hang', 'start_fail': 'crash', 'start_implied': 'ok', 'term_fail': 'crash', 'dirty_term': 'crash', 'nostart': 'ok'}
RETRY_MS = {'crash': '3000', 'stuck': '1500', 'pre_stuck': '1500'}

def case(mode):
    d = root / mode; d.mkdir()
    upstream, listen, ilog, mlog, heal = d/'up.sock', d/'owner.sock', d/'owner.log', d/'mock.log', d/'heal'
    env = os.environ.copy()
    env.update(MOCK_TG_TRACE='1', ICUDAD_UP_TIMEOUT_MS='2000', ICUDAD_DRAIN_MS='1000',
               ICUDAD_CLEAR_MS='1000', ICUDAD_COLD_MS='1200', COLD_FAKE_MODE=FAKE_MODE.get(mode, mode), COLD_FAKE_HEAL=str(heal),
               ICUDAD_RETRY_MS=RETRY_MS.get(mode, '300'), ICUDAD_RETRY_MAX_MS=RETRY_MS.get(mode, '600'))
    env['MOCK_TG_COLD_RESET'] = '1'
    if mode == 'stuck': env['MOCK_TG_COLD_STUCK_ONCE'] = '1'
    if mode == 'pre_stuck': env['MOCK_TG_COLD_PRE_STUCK_ONCE'] = '1'
    ip = mp = None
    with mlog.open('w') as mo, ilog.open('w') as io:
        try:
            mp = subprocess.Popen([str(build/'mock_tg'), '--listen', str(upstream)], stdout=mo, stderr=subprocess.STDOUT, env=env)
            if not wait_for(upstream.exists): raise RuntimeError('mock did not start')
            args = [str(build/'icudad'), '--listen', str(listen), '--upstream', str(upstream)]
            real_helper = mode in REAL
            at_start = mode.startswith('start_')
            helper = build/'icuda-cold'
            if not real_helper:
                helper = d/'cold-fake'
                shutil.copy2(build/'cold-fake', helper)
            if mode != 'start_implied': args += ['--confirm-start']
            if mode not in ('off', 'start_off'): args += ['--cold-helper', str(helper)]
            if not at_start and mode != 'supervised': heal.touch()
            if mode == 'start_resident': preset(upstream, 0x1234, mode)
            elif real_helper: preset(upstream, 0, mode)
            if mode == 'supervised':
                args = [str(build/'icuda-supervise'), '--bmclear', str(build/'icuda-bmclear'), '--sock', str(upstream), '--grace-s', '30', '--',
                        str(build/'icudad'), '--card', '--confirm-start', '--listen', str(listen), '--cold-helper', str(helper)]
            ip = subprocess.Popen(args, stdout=io, stderr=subprocess.STDOUT, env=env)
            if not wait_for(listen.exists): raise RuntimeError('icudad did not start')
            if mode == 'supervised':
                failed = wait_for(lambda: 'failed or timed out' in read(ilog))
                check(failed, 'supervised: the start helper failed')
                if not failed: return
                check(refused(listen), 'supervised: a client is refused while the card is not confirmed cold')
                ip.terminate()
                check(wait_for(lambda: ip.poll() is not None, 20), 'supervised: the supervisor exits in time')
                log = read(ilog)
                gone = log.find('exited 4')
                check(ip.returncode == 1 and 0 <= gone < log.find('one-shot clear exited 0', gone) and 'read bus master back off: exiting 1' in log,
                      'supervised: icudad exits 4, the supervisor runs its one-shot clear and exits 1 (launchd restarts the pair)')
                check('client 1 connected' not in log, 'supervised: no client was served')
                return
            if at_start:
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
                    helper_at = log.find('cold-fake: wrote bus master on')
                    check(0 <= helper_at < log.find('bus master off and read back', helper_at), 'start_term: a stop during the start helper exits only after a verified clear')
                    check(ip.returncode == 4 and 'NOT confirmed cold' in log[helper_at:], 'start_term: the killed start helper makes the exit 4, card not confirmed cold')
                    check('client 1 connected' not in log, 'start_term: no client was served')
                    return
                if mode == 'start_fail':
                    failed = wait_for(lambda: 'failed or timed out' in read(ilog))
                    check(failed, 'start_fail: the start helper failed')
                    if not failed: return
                    check(refused(listen), 'start_fail: a client is refused while the start helper has not confirmed the card cold')
                    check('client 1 connected' not in read(ilog), 'start_fail: no client served before a helper exits 0')
                    heal.touch()
                    healed = wait_for(lambda: 'cold helper exited 0: card reported cold' in read(ilog))
                    check(healed, 'start_fail: a later helper exits 0')
                    if not healed: return
                    nxt = connect(listen)
                    status, cmd = rpc(nxt)
                    nxt.close()
                    log = read(ilog)
                    check(status == 0 and not (cmd & 4) and log.find('cold helper exited 0') < log.find('client 1 connected'), 'start_fail: first client accepted only after a helper exited 0')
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
            if mode != 'off':
                done = wait_for(lambda: 'teardown of the cold helper done' in read(ilog))
                log = read(ilog)
                check(done and 'cold helper exited 0: card reported cold' in log and 'client 1 connected' not in log, mode+': the helper confirms the card cold at start, before any client')
                if not done: return
            base = len(read(ilog))
            cur = lambda: read(ilog)[base:]
            client = connect(listen)
            check(rpc(client)[0] == 0, mode+': initial client served')
            if real_helper:
                for addr, value in [(0, 0x170000a1), (0xa00, 0x17000000), (0x118128, 1),
                                    (0x118234, 0xff), (0x1fa828, 0 if mode == 'cold' else 0x1234)]:
                    mmio_write(client, addr, value)
                check(rpc(client)[0] == 0, mode+': mock register writes fenced')
            if mode in FAKE_FAIL or mode in ('term_fail', 'dirty_term'): heal.unlink()
            if mode == 'nostart': os.chmod(helper, 0o644)
            if mode in ('term', 'term_fail'):
                ip.terminate()
                check(wait_for(lambda: ip.poll() is not None), mode+': exits in time')
                client.close()
                log = cur()
                if mode == 'term': check(ip.returncode == 0, 'term: verified exit 0')
                else: check(ip.returncode == 4 and 'NOT confirmed cold' in log, 'term_fail: a stop after a failed helper exits 4, card not confirmed cold')
                helper_at = log.find('cold-fake: wrote bus master on')
                clear1 = log.find('bus master off')
                clear2 = log.find('bus master off', helper_at)
                check(0 <= clear1 < helper_at < clear2, mode+': helper runs between verified clears')
                check(log.count('started on its private session') == 1, mode+': no recursive helper')
                check('client 2 connected' not in log, mode+': no client after the stop')
                return
            started = time.monotonic()
            client.close()
            if mode == 'off':
                check(wait_for(lambda: 'teardown of client 1 done' in read(ilog)), 'off: teardown')
                check('cold helper' not in read(ilog), 'off: no helper')
                return
            if mode == 'nostart':
                failed = wait_for(lambda: 'cold helper could not start' in cur())
                check(failed, 'nostart: the helper could not be started')
                if not failed: return
            else:
                marker = 'icuda-cold: firmware' if real_helper else 'cold-fake: wrote bus master on'
                helper_started = wait_for(lambda: marker in cur())
                check(helper_started, mode+': helper ran as private client')
                if not helper_started: return
                if mode == 'hang':
                    check(refused(listen), 'hang: waiting client told why')
                finished = wait_for(lambda: 'teardown of the cold helper done' in cur())
                check(finished, mode+': helper teardown completed')
                if not finished: return
            failed_at = -1
            if mode in FAILING:
                failure = 'cold helper could not start' if mode == 'nostart' else 'failed or timed out'
                failed_at = cur().find(failure)
                check(failed_at >= 0, mode+': the helper failure is logged')
                check(refused(listen), mode+': the next client is refused after the helper did not confirm the card cold')
            if mode == 'dirty_term':
                ip.terminate()
                check(wait_for(lambda: ip.poll() is not None), 'dirty_term: exits in time')
                log = cur()
                check(ip.returncode == 4 and 'NOT confirmed cold' in log, 'dirty_term: a stop while the card is not confirmed cold exits 4')
                check('client 2 connected' not in log, 'dirty_term: no client after the failed helper')
                return
            if mode != 'nostart':
                log = cur()
                start = log.find('started on its private session')
                first_clear = log.find('clear: PCI_COMMAND read')
                helper_write = log.find(marker)
                helper_clear = log.find('clear: PCI_COMMAND read', helper_write)
                helper_end = log.find('teardown of the cold helper done', helper_write)
                first = log[:helper_end]
                check(0 <= first_clear < start < helper_write < helper_clear < helper_end, mode+': clears verified on both sides of helper')
                check(first.count('started on its private session') == 1, mode+': no recursive helper')
                check(('failed or timed out' in first) == (mode in ('crash', 'signal', 'hang', 'stuck', 'pre_stuck')), mode+': status logged')
                if real_helper:
                    check(('resetting without booting GSP-RM' in first) == (mode != 'cold'), mode+': resident reset rule')
                    check(('cold helper exited 0: card reported cold' in first) == (mode not in ('stuck', 'pre_stuck')), mode+': real helper status')
                    if mode == 'stuck': check('memory decode or bus master not verified after the reset' in log, 'stuck: rejected failed command readback')
                    if mode == 'pre_stuck': check('bus master not verified off before the reset' in log, 'pre_stuck: rejected failed command readback')
                    check('bus master on' not in log[start:helper_end], mode+': helper never turns bus master on')
                if mode == 'hang':
                    check('exceeded its hard deadline: SIGKILL' in first and '(signal 9)' in first, 'hang: SIGKILL confirmed by wait status')
                    check(time.monotonic() - started < 3.5, 'hang: bounded completion')
                if mode == 'signal':
                    check('(signal 15)' in first, 'signal: the helper death by signal is logged')
            if mode in FAILING:
                check('client 2 connected' not in cur(), mode+': no client served while the card is not confirmed cold')
                if mode == 'nostart': os.chmod(helper, 0o755)
                elif mode in FAKE_FAIL: heal.touch()
                healed = wait_for(lambda: 'cold helper exited 0: card reported cold' in cur()[failed_at:])
                check(healed, mode+': a later helper exits 0')
                if not healed: return
            mark = len(cur())
            nxt = connect(listen)
            status, cmd = rpc(nxt)
            check(status == 0 and not (cmd & 4), mode+': next client accepted with bus master off')
            nxt.close()
            check(wait_for(lambda: 'teardown of the cold helper done' in cur()[mark:]), mode+': helper runs after that client too')
        except Exception as e:
            check(False, mode+': '+repr(e))
        finally:
            stop(ip); stop(mp)

ALL = ('off', 'ok', 'crash', 'signal', 'hang', 'nostart', 'cold', 'resident', 'stuck', 'pre_stuck', 'term', 'term_fail', 'dirty_term',
       'start_ok', 'start_resident', 'start_off', 'start_term', 'start_fail', 'start_implied', 'supervised')
for mode in (sys.argv[2:] or ALL): case(mode)
print('cold-integration: %d checks run, %d failed (logs in %s)' % (checks, fails, root), flush=True)
sys.exit(1 if fails or not checks else 0)
