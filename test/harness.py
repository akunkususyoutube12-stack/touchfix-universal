#!/usr/bin/env python3
"""End-to-end tests for tfbridge (TFTEST build) using FIFOs as fake input devices."""
import os, sys, time, struct, subprocess, signal, tempfile, shutil

HERE = os.path.dirname(os.path.abspath(__file__))
BIN = os.environ.get('TFB_BIN', os.path.join(HERE, 'tfbridge_test'))
PRE = os.environ.get('TFB_PRE', '').split()
DUMPSYS = os.path.join(HERE, 'fake_dumpsys.sh')
WORK = os.path.join(HERE, 'work')
KEV = struct.Struct('=IIHHi' if os.environ.get('TFB_KEV32') else '=QQHHi')
EV_SYN, EV_KEY, EV_ABS = 0, 1, 3
SLOT, TID, X, Y, MAJ = 0x2f, 0x39, 0x35, 0x36, 0x30
BTN_TOUCH = 0x14a
KEY_VOLUMEDOWN, KEY_VOLUMEUP, KEY_WAKEUP = 114, 115, 143

DEFCFG = {'BRIDGE': '1', 'HOLD': '80', 'TAP': '20', 'GHOST': 'auto', 'STUCK': '0', 'DEV': ''}


def mono_us():
    return int(time.monotonic() * 1e6)


def psleep(sec):
    end = time.monotonic() + sec
    while True:
        left = end - time.monotonic()
        if left <= 0:
            return
        time.sleep(min(left, 0.002) if left < 0.01 else left - 0.005)


class Env:
    def __init__(self, name, cfg=None, dump_mode='ok', extra=None, idc=None):
        os.makedirs(WORK, exist_ok=True)
        self.dir = tempfile.mkdtemp(prefix=name + '_', dir=WORK)
        self.ts = os.path.join(self.dir, 'ts.fifo'); os.mkfifo(self.ts)
        self.keys = os.path.join(self.dir, 'keys.fifo'); os.mkfifo(self.keys)
        self.out = os.path.join(self.dir, 'out.txt')
        self.cfg = os.path.join(self.dir, 'config.txt')
        self.log = os.path.join(self.dir, 'log.txt')
        self.run = os.path.join(self.dir, 'run')
        self.devcfg = os.path.join(self.dir, 'devices')
        self.psy = os.path.join(self.dir, 'psy')  # /sys/class/power_supply palsu
        for name, files in (('usb', {'type': 'USB', 'online': '0'}),
                            ('battery', {'type': 'Battery', 'status': 'Discharging'})):
            os.makedirs(os.path.join(self.psy, name))
            for k, v in files.items():
                with open(os.path.join(self.psy, name, k), 'w') as f:
                    f.write(v + '\n')
        roots = os.path.join(self.dir, 'roots')
        os.makedirs(os.path.join(roots, 'vendor/usr/idc'))
        if idc is not None:
            with open(os.path.join(roots, 'vendor/usr/idc/fts_ts.idc'), 'w') as f:
                f.write(idc)
        c = dict(DEFCFG)
        c.update(cfg or {})
        with open(self.cfg, 'w') as f:
            f.write('# test\n' + ''.join('%s=%s\n' % kv for kv in c.items()))
        self.env = dict(os.environ, TF_FAKE_TS=self.ts, TF_FAKE_KEYS=self.keys, TF_FAKE_OUT=self.out,
                        TOUCHFIX_MODDIR=self.dir, TOUCHFIX_CFG=self.cfg, TOUCHFIX_LOG=self.log,
                        TOUCHFIX_RUNDIR=self.run, TOUCHFIX_DEVCFG_OUT=self.devcfg,
                        TOUCHFIX_DEVCFG_ROOTS=os.path.join(roots, 'vendor/usr'), TOUCHFIX_DUMPSYS=DUMPSYS,
                        FAKE_DUMP_MODE=dump_mode, FAKE_DUMP_COUNTER=os.path.join(self.dir, 'dcount'),
                        TOUCHFIX_RETRY_MS='1500', TOUCHFIX_PSY=self.psy,
                        TOUCHFIX_CHGNODE=os.path.join(self.dir, 'no_chip_node'))
        self.env.update(extra or {})
        self.tsw = os.open(self.ts, os.O_RDWR | os.O_NONBLOCK)
        self.kw = os.open(self.keys, os.O_RDWR | os.O_NONBLOCK)
        self.errf = open(os.path.join(self.dir, 'stderr.txt'), 'w')
        self.p = subprocess.Popen(PRE + [BIN, 'start', '-f', '-z', '+0700'], env=self.env, stdout=self.errf,
                                  stderr=self.errf)
        self.tid = 1000
        self.marks = {}

    def cmd(self, *args):
        r = subprocess.run(PRE + [BIN] + list(args), env=self.env, capture_output=True, text=True, timeout=10)
        return r.stdout + r.stderr

    def lines(self):
        try:
            with open(self.out) as f:
                return f.read().splitlines()
        except FileNotFoundError:
            return []

    def logtxt(self):
        try:
            with open(self.log) as f:
                return f.read()
        except FileNotFoundError:
            return ''

    def wait(self, pred, timeout=10.0, what='condition'):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            if pred():
                return True
            time.sleep(0.02)
        raise AssertionError('timeout waiting for ' + what + '\nLOG:\n' + self.logtxt())

    def wait_grab(self, n=1, timeout=10.0):
        self.wait(lambda: self.lines().count('GRAB 1') >= n, timeout, 'GRAB 1 #%d' % n)
        time.sleep(0.05)

    def frame(self, evs):
        t = time.monotonic()
        sec = int(t); usec = int((t - sec) * 1e6)
        data = b''.join(KEV.pack(sec, usec, ty, co, va) for ty, co, va in evs) + KEV.pack(sec, usec, 0, 0, 0)
        os.write(self.tsw, data)
        return mono_us()

    def key(self, code, val):
        t = time.monotonic(); sec = int(t); usec = int((t - sec) * 1e6)
        os.write(self.kw, KEV.pack(sec, usec, EV_KEY, code, val) + KEV.pack(sec, usec, 0, 0, 0))

    # touch helpers
    def down(self, slot, x, y, btn=True):
        self.tid += 1
        evs = [(EV_ABS, SLOT, slot), (EV_ABS, TID, self.tid), (EV_ABS, X, x), (EV_ABS, Y, y), (EV_ABS, MAJ, 9)]
        if btn:
            evs.append((EV_KEY, BTN_TOUCH, 1))
        return self.frame(evs)

    def move(self, slot, x, y):
        return self.frame([(EV_ABS, SLOT, slot), (EV_ABS, X, x), (EV_ABS, Y, y)])

    def up(self, slot, last=True):
        evs = [(EV_ABS, SLOT, slot), (EV_ABS, TID, -1)]
        if last:
            evs.append((EV_KEY, BTN_TOUCH, 0))
        return self.frame(evs)

    def drag(self, slot, x0, y0, x1, y1, ms, step_ms=8):
        n = max(1, int(ms / step_ms))
        for i in range(1, n + 1):
            psleep(step_ms / 1000)
            self.move(slot, int(x0 + (x1 - x0) * i / n), int(y0 + (y1 - y0) * i / n))
        return x1, y1

    def charge(self, on):
        with open(os.path.join(self.psy, 'usb', 'online'), 'w') as f:
            f.write('1\n' if on else '0\n')

    def state(self, k):
        try:
            for l in open(os.path.join(self.run, 'state')):
                if l.startswith(k + '='):
                    return l.strip().split('=', 1)[1]
        except FileNotFoundError:
            pass
        return None

    def plug(self):
        self.charge(1)
        self.wait(lambda: 'mode cas AKTIF' in self.logtxt(), 3, 'mode cas AKTIF')

    def stop(self):
        if self.p.poll() is None:
            self.p.send_signal(signal.SIGTERM)
            try:
                self.p.wait(6)
            except subprocess.TimeoutExpired:
                self.p.kill()
        os.close(self.tsw); os.close(self.kw); self.errf.close()

    def cfgval(self, k):
        for l in open(self.cfg):
            if l.startswith(k + '='):
                return l.strip().split('=', 1)[1]
        return None

    def bridge_pid(self):
        try:
            for l in open(os.path.join(self.run, 'state')):
                if l.startswith('pid='):
                    return int(l[4:])
        except FileNotFoundError:
            pass
        return 0


def decode(lines):
    contacts, keys = [], []
    cur, active, xy = 0, {}, {}
    for line in lines:
        p = line.split()
        if not p or p[0] != 'E':
            continue
        t, ty, co, va = int(p[1]), int(p[2]), int(p[3]), int(p[4])
        if ty == EV_ABS and co == SLOT:
            cur = va
        elif ty == EV_ABS and co == TID:
            if va >= 0:
                assert cur not in active, 'new tid on active slot without release'
                c = {'tid': va, 'slot': cur, 't0': t, 't1': None, 'pts': []}
                active[cur] = c
                contacts.append(c)
            else:
                c = active.pop(cur, None)
                assert c is not None, 'release of inactive slot %d' % cur
                c['t1'] = t
        elif ty == EV_ABS and co in (X, Y):
            v = xy.setdefault(cur, [0, 0])
            v[0 if co == X else 1] = va
        elif ty == EV_SYN:
            for s, c in active.items():
                c['pts'].append((t, xy.get(s, [0, 0])[0], xy.get(s, [0, 0])[1]))
        elif ty == EV_KEY:
            keys.append((t, co, va))
    tids = [c['tid'] for c in active.values()]
    assert len(tids) == len(set(tids)), 'duplicate active tracking ids'
    return contacts, keys


RESULTS = []


def check(name, cond, info=''):
    RESULTS.append((name, bool(cond)))
    print(('  OK   ' if cond else '  FAIL ') + name + (('  [' + info + ']') if info else ''))


def test(fn):
    def wrap():
        print('== ' + fn.__name__)
        try:
            fn()
        except AssertionError as e:
            check(fn.__name__ + ' (exception)', False, str(e)[:1500])
        except Exception as e:
            check(fn.__name__ + ' (error)', False, repr(e))
    wrap.__name__ = fn.__name__
    return wrap


@test
def t01_tap_and_btn():
    e = Env('tap')
    try:
        e.wait_grab()
        t_down = e.down(0, 500, 1000)
        psleep(0.06)
        t_up = e.up(0)
        time.sleep(0.25)
        cs, keys = decode(e.lines())
        check('tap: one contact', len(cs) == 1, str(len(cs)))
        if cs:
            lat = (cs[0]['t0'] - t_down) / 1000
            rel = (cs[0]['t1'] - t_up) / 1000
            check('tap: down passes immediately (<5ms)', lat < 5, '%.1f ms' % lat)
            check('tap: release delayed ~TAP 20ms', 15 <= rel <= 32, '%.1f ms' % rel)
        bt = [k for k in keys if k[1] == BTN_TOUCH]
        check('tap: BTN_TOUCH 1 then 0', [k[2] for k in bt] == [1, 0], str(bt))
    finally:
        e.stop()


@test
def t02_hold_short_drop_stitched():
    e = Env('drop30')
    try:
        e.wait_grab()
        e.down(0, 500, 1000)
        x, y = e.drag(0, 500, 1000, 560, 1000, 300)
        e.up(0)
        psleep(0.03)
        e.down(0, x + 5, y)
        e.drag(0, x + 5, y, x + 60, y, 200)
        e.up(0)
        time.sleep(0.3)
        cs, _ = decode(e.lines())
        check('drop 30ms during hold -> ONE continuous contact', len(cs) == 1, '%d contacts' % len(cs))
        time.sleep(2.6)
        st = e.cmd('stat')
        check('stat shows stitch', 'Disambung   : 1' in st, st.split('\n')[3] if st.count('\n') > 3 else st)
    finally:
        e.stop()


@test
def t03_hold_long_drop_not_stitched():
    e = Env('drop150')
    try:
        e.wait_grab()
        e.down(0, 500, 1000)
        x, y = e.drag(0, 500, 1000, 520, 1000, 300)
        t_up = e.up(0)
        psleep(0.15)
        e.down(0, x, y)
        psleep(0.2)
        e.up(0)
        time.sleep(0.3)
        cs, _ = decode(e.lines())
        check('drop 150ms -> two contacts', len(cs) == 2, '%d' % len(cs))
        if cs:
            rel = (cs[0]['t1'] - t_up) / 1000
            check('first released after HOLD ~80ms', 75 <= rel <= 95, '%.1f ms' % rel)
        time.sleep(2.6)
        st = e.cmd('stat')
        check('near-miss counted', 'Putus>jeda  : 1' in st, st)
    finally:
        e.stop()


@test
def t04_rapid_taps_not_merged():
    e = Env('rapid')
    try:
        e.wait_grab()
        for i in range(5):
            e.down(0, 300, 1800)
            psleep(0.045)
            e.up(0)
            psleep(0.045)
        time.sleep(0.3)
        cs, _ = decode(e.lines())
        check('5 rapid taps (45ms gaps) stay 5 taps', len(cs) == 5, '%d' % len(cs))
    finally:
        e.stop()


@test
def t05_flicker_tap_merged():
    e = Env('flicker')
    try:
        e.wait_grab()
        e.down(0, 300, 1800)
        psleep(0.03)
        e.up(0)
        psleep(0.008)
        e.down(0, 302, 1801)
        psleep(0.04)
        e.up(0)
        time.sleep(0.2)
        cs, _ = decode(e.lines())
        check('8ms flicker inside a tap -> single tap', len(cs) == 1, '%d' % len(cs))
    finally:
        e.stop()


@test
def t06_two_fingers_one_drops():
    e = Env('two')
    try:
        e.wait_grab()
        e.down(0, 200, 2000)
        psleep(0.05)
        e.down(1, 800, 600, btn=False)
        x, y = e.drag(1, 800, 600, 830, 650, 200)
        e.up(1, last=False)
        psleep(0.04)
        e.down(2, x + 4, y + 3, btn=False)
        e.drag(2, x + 4, y + 3, x + 40, y + 40, 150)
        e.up(2, last=False)
        psleep(0.02)
        e.up(0)
        time.sleep(0.3)
        cs, _ = decode(e.lines())
        check('two fingers, B drops 40ms & returns in other slot -> 2 contacts', len(cs) == 2, '%d' % len(cs))
        if len(cs) == 2:
            a = [c for c in cs if c['pts'] and abs(c['pts'][0][1] - 200) < 50]
            check('finger A untouched (single contact at 200,2000)', len(a) == 1)
    finally:
        e.stop()


@test
def t07_fast_drag_drop_stitched():
    e = Env('fastdrag')
    try:
        e.wait_grab()
        e.down(0, 100, 1200)
        e.drag(0, 100, 1200, 130, 1230, 500)          # analog held for a while (long contact)
        x, y = e.drag(0, 130, 1230, 730, 1230, 200)  # then a fast move: 3 px/ms
        e.up(0)
        psleep(0.05)
        e.down(0, x + 150, y)  # finger kept moving during the gap
        e.drag(0, x + 150, y, x + 300, y, 50)
        e.up(0)
        time.sleep(0.3)
        cs, _ = decode(e.lines())
        check('long contact, fast move (3px/ms), 50ms drop, reappears 150px ahead -> stitched', len(cs) == 1, '%d' % len(cs))
    finally:
        e.stop()


@test
def t08_far_reappear_not_stitched():
    e = Env('far')
    try:
        e.wait_grab()
        e.down(0, 200, 1200)
        psleep(0.3)
        e.up(0)
        psleep(0.03)
        e.down(0, 850, 400)
        psleep(0.1)
        e.up(0)
        time.sleep(0.3)
        cs, _ = decode(e.lines())
        check('still finger lifts, other place touched 30ms later -> 2 contacts', len(cs) == 2, '%d' % len(cs))
    finally:
        e.stop()


@test
def t09_ghost_on_filters_blip():
    e = Env('ghoston', cfg={'GHOST': 'on'})
    try:
        e.wait_grab()
        e.down(0, 600, 600)
        psleep(0.004)
        e.up(0)
        time.sleep(0.15)
        cs, _ = decode(e.lines())
        check('ghost on: 4ms blip removed', len(cs) == 0, '%d' % len(cs))
        t_down = e.down(0, 300, 300)
        psleep(0.06)
        e.up(0)
        time.sleep(0.2)
        cs, _ = decode(e.lines())
        check('ghost on: real tap still works', len(cs) == 1, '%d' % len(cs))
        if cs:
            lat = (cs[0]['t0'] - t_down) / 1000
            check('ghost on: down delayed ~12ms', 10 <= lat <= 22, '%.1f ms' % lat)
        t_down = e.down(0, 300, 1300)
        e.drag(0, 300, 1300, 300, 1500, 16, 4)  # fast swipe start: confirm early on movement
        e.up(0)
        time.sleep(0.2)
        cs, _ = decode(e.lines())
        check('ghost on: swipe confirmed by movement', len(cs) == 2, '%d' % len(cs))
    finally:
        e.stop()


@test
def t10_ghost_auto_activates():
    e = Env('ghostauto')
    try:
        e.wait_grab()
        for i in range(6):
            e.down(0, 100 + i * 150, 500)
            psleep(0.004)
            e.up(0)
            psleep(0.1)
        time.sleep(0.2)
        check('auto: activation logged', 'AKTIF otomatis' in e.logtxt())
        n0 = len(decode(e.lines())[0])
        e.down(0, 500, 2200)
        psleep(0.004)
        e.up(0)
        time.sleep(0.15)
        n1 = len(decode(e.lines())[0])
        check('auto: blips before activation passed (6)', n0 == 6, str(n0))
        check('auto: blip after activation filtered', n1 == n0, '%d -> %d' % (n0, n1))
        st = e.cmd('status')
        check('status shows ghost auto active', 'filter ghost aktif otomatis' in st, st)
    finally:
        e.stop()


@test
def t11_volume_keys_do_not_stop_touchfix():
    # v2.3: tombol darurat dihapus. Vol+ & Vol- yang ditahan lama tidak boleh mematikan TouchFix.
    e = Env('vol')
    try:
        e.wait_grab()
        e.down(0, 500, 500)  # jari tetap di layar selama tombol volume ditahan
        e.key(KEY_VOLUMEUP, 1)
        e.key(KEY_VOLUMEDOWN, 1)
        time.sleep(4.0)
        e.key(KEY_VOLUMEUP, 0)
        e.key(KEY_VOLUMEDOWN, 0)
        e.move(0, 520, 500)
        e.up(0)
        time.sleep(0.4)
        L = e.lines()
        check('vol+ & vol- 4s: bridge keeps running', 'DESTROY' not in L and e.p.poll() is None)
        cs, _ = decode(L)
        check('vol+ & vol- 4s: finger stays one contact', len(cs) == 1 and cs[0]['t1'] is not None, str(cs)[:200])
        check('vol+ & vol- 4s: BRIDGE still 1', e.cfgval('BRIDGE') == '1', str(e.cfgval('BRIDGE')))
        st = e.cmd('status')
        check('status: AKTIF, no emergency text', 'AKTIF' in st and 'darurat' not in st.lower(), st)
        check('log: no emergency text', 'darurat' not in e.logtxt().lower(), e.logtxt()[-400:])
        e.cmd('stop')
        e.p.wait(5)
        with open(e.cfg) as f:
            txt = f.read()
        with open(e.cfg, 'w') as f:
            f.write(txt.replace('BRIDGE=1', 'BRIDGE=0'))
        out = e.cmd('start', '-f')
        check('start refuses while BRIDGE=0', 'dimatikan' in out, out)
    finally:
        e.stop()


@test
def t13_watchdog_kills_hung_bridge():
    e = Env('wd')
    try:
        e.wait_grab()
        pid = e.bridge_pid()
        os.kill(pid, signal.SIGSTOP)
        e.wait(lambda: 'Watchdog' in e.logtxt(), 6, 'watchdog')
        e.wait_grab(2, 10)
        check('watchdog killed hung bridge and supervisor restarted it', e.lines().count('CREATE touchfix-ts') >= 2)
        e.down(0, 400, 400); psleep(0.05); e.up(0)
        time.sleep(0.2)
        cs, _ = decode([l for l in e.lines()])
        check('touch works after restart', len(cs) >= 1)
    finally:
        e.stop()


@test
def t14_live_check_fail_disables():
    e = Env('nolive', dump_mode='nolive')
    try:
        e.wait_grab()
        for i in range(3):
            e.down(0, 500, 900); psleep(0.06); e.up(0)
            time.sleep(1.3)
            if e.p.poll() is not None:
                break
        e.p.wait(8)
        lg = e.logtxt()
        check('liveness fail detected', 'GAGAL cek 2' in lg, lg[-600:])
        check('liveness fail: ungrabbed', 'GRAB 0' in e.lines())
        check('liveness fail: BRIDGE=0', e.cfgval('BRIDGE') == '0')
    finally:
        e.stop()


@test
def t15_verify_mismatch_never_grabs():
    e = Env('mismatch', dump_mode='mismatch')
    try:
        e.p.wait(20)
        lg = e.logtxt()
        check('mismatch: never grabbed', 'GRAB 1' not in e.lines())
        check('mismatch: reason logged', 'beda dengan layar asli: XScale: 1.000' in lg, lg[-500:])
        check('mismatch: retried once', lg.count('GAGAL cek 1') == 2, str(lg.count('GAGAL cek 1')))
    finally:
        e.stop()


@test
def t16_disabled_viewport_never_grabs():
    e = Env('disabled', dump_mode='disabled')
    try:
        e.p.wait(20)
        check('DISABLED mode: never grabbed', 'GRAB 1' not in e.lines())
        check('DISABLED reason', 'DISABLED' in e.logtxt())
    finally:
        e.stop()


@test
def t17_device_appears_late():
    e = Env('late', extra={'FAKE_ABSENT_N': '3'})
    try:
        e.wait_grab(1, 12)
        check('virtual device registered late -> retried then grabbed', True)
    finally:
        e.stop()


@test
def t18_unknown_format_continues():
    e = Env('noformat', dump_mode='noformat')
    try:
        e.wait_grab()
        e.down(0, 500, 900); psleep(0.06); e.up(0)
        e.wait(lambda: 'tidak bisa dipastikan' in e.logtxt(), 4, 'unknown liveness')
        time.sleep(0.5)
        check('unknown liveness keeps running', e.p.poll() is None)
    finally:
        e.stop()


@test
def t19_live_ok():
    e = Env('liveok')
    try:
        e.wait_grab()
        e.down(0, 500, 900); psleep(0.06); e.up(0)
        e.wait(lambda: 'Cek 2 OK' in e.logtxt(), 4, 'live ok')
        check('liveness OK logged', True)
        st = e.cmd('status')
        check('status AKTIF + cek ok', 'AKTIF' in st and 'Cek sentuh  : ok' in st, st)
    finally:
        e.stop()


@test
def t20_stuck_release():
    e = Env('stuck', cfg={'STUCK': '2'})
    try:
        e.wait_grab()
        t0 = e.down(0, 700, 700)
        time.sleep(3.0)
        e.up(0)
        time.sleep(0.3)
        cs, _ = decode(e.lines())
        check('stuck: one contact', len(cs) == 1, str(len(cs)))
        if cs:
            dur = (cs[0]['t1'] - t0) / 1e6
            check('stuck: force-released after ~2s', 1.9 <= dur <= 2.7, '%.2f s' % dur)
        check('stuck logged', 'nyangkut' in e.logtxt())
    finally:
        e.stop()


@test
def t21_reload_changes_hold():
    e = Env('reload')
    try:
        e.wait_grab()
        def hold_drop(gap):
            e.down(0, 500, 1000); psleep(0.2); e.up(0); psleep(gap); e.down(0, 502, 1001); psleep(0.1); e.up(0)
            time.sleep(0.3)
        hold_drop(0.06)
        n1 = len(decode(e.lines())[0])
        with open(e.cfg) as f:
            s = f.read().replace('HOLD=80', 'HOLD=40')
        with open(e.cfg, 'w') as f:
            f.write(s)
        out = e.cmd('reload')
        e.wait(lambda: 'jeda 40 ms' in e.logtxt(), 3, 'reload')
        hold_drop(0.06)
        n2 = len(decode(e.lines())[0]) - n1
        check('HOLD 80: 60ms drop stitched', n1 == 1, str(n1))
        check('after reload HOLD 40: 60ms drop not stitched', n2 == 2, str(n2))
    finally:
        e.stop()


@test
def t22_key_passthrough():
    e = Env('keys')
    try:
        e.wait_grab()
        e.frame([(EV_KEY, KEY_WAKEUP, 1)])
        e.frame([(EV_KEY, KEY_WAKEUP, 0)])
        time.sleep(0.15)
        _, keys = decode(e.lines())
        w = [k[2] for k in keys if k[1] == KEY_WAKEUP]
        check('gesture key (KEY_WAKEUP) forwarded', w == [1, 0], str(w))
    finally:
        e.stop()


@test
def t23_sigterm_releases_held_touch():
    e = Env('term')
    try:
        e.wait_grab()
        e.down(0, 100, 100)
        psleep(0.1)
        e.p.send_signal(signal.SIGTERM)
        e.p.wait(5)
        L = e.lines()
        cs, keys = decode(L)
        check('stop: touch released', len(cs) == 1 and cs[0]['t1'] is not None)
        check('stop: BTN_TOUCH back to 0', [k[2] for k in keys if k[1] == BTN_TOUCH][-1:] == [0])
        check('stop: destroyed and ungrabbed', L.index('DESTROY') < L.index('GRAB 0') if 'GRAB 0' in L else False)
    finally:
        e.stop()


@test
def t24_idc_copied():
    e = Env('idc', idc='touch.deviceType = touchScreen\ntouch.orientationAware = 1\nkeyboard.layout = fts_ts\n')
    try:
        e.wait_grab()
        p = os.path.join(e.devcfg, 'idc', 'touchfix-ts.idc')
        txt = open(p).read()
        check('IDC copied from real device', 'keyboard.layout = fts_ts' in txt and 'fts_ts.idc' in txt, txt)
        check('IDC gets device.internal, keeps one deviceType', 'device.internal = 1' in txt and txt.count('touch.deviceType') == 1)
        abs_lines = [l for l in e.lines() if l.startswith('ABS ')]
        check('virtual tracking id range widened to 0..65535', 'ABS 57 0 65535' in abs_lines, str(abs_lines))
        check('virtual slot range 0..9', 'ABS 47 0 9' in abs_lines)
    finally:
        e.stop()


@test
def t25_many_contacts_ids_unique():
    e = Env('many')
    try:
        e.wait_grab()
        # long-held finger in slot 0 while 40 taps happen in slot 1 -> ids must never collide
        e.down(0, 100, 100)
        for i in range(40):
            e.down(1, 900, 300 + (i % 2) * 1500, btn=False)
            psleep(0.03)
            e.up(1, last=False)
            psleep(0.03)
        e.up(0)
        time.sleep(0.3)
        cs, _ = decode(e.lines())
        check('41 contacts, decode found no duplicate active ids', len(cs) == 41, str(len(cs)))
    finally:
        e.stop()


@test
def t26_cli_commands():
    e = Env('cli')
    try:
        e.wait_grab()
        st = e.cmd('status')
        check('status prints device', 'fts_ts' in st and 'touchfix-ts' in st, st)
        pr = e.cmd('probe')
        check('probe finds touchscreen, no volume-key line', 'Layar sentuh: fts_ts' in pr and 'Tombol vol' not in pr, pr)
        out = e.cmd('start', '-f')
        check('second start detects running instance', 'sudah berjalan' in out, out)
        out = e.cmd('stop')
        check('stop command', 'berhenti' in out, out)
        e.p.wait(5)
        check('supervisor gone after stop', e.p.returncode is not None)
    finally:
        e.stop()


@test
def t27_live_verbose_log():
    e = Env('verbose')
    try:
        e.wait_grab()
        r = subprocess.Popen(PRE + [BIN, 'live', '3'], env=e.env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        time.sleep(0.5)
        e.down(0, 500, 1000); e.drag(0, 500, 1000, 540, 1000, 250); e.up(0)
        psleep(0.025); e.down(0, 542, 1000); psleep(0.15); e.up(0)
        out, _ = r.communicate(timeout=10)
        check('live shows stitched drop', 'SAMBUNG: putus' in out, out[-400:])
    finally:
        e.stop()


@test
def t28_syn_dropped_recovers():
    e = Env('dropped')
    try:
        e.wait_grab()
        e.down(0, 500, 1000); psleep(0.2)
        e.frame([(EV_SYN, 3, 0), (EV_ABS, X, 510)])   # SYN_DROPPED, junk, then SYN_REPORT
        time.sleep(0.2)
        e.move(0, 520, 1000)                           # ignored: slot inactive after resync
        e.down(1, 100, 100); psleep(0.05); e.up(1)
        time.sleep(0.3)
        cs, _ = decode(e.lines())
        check('SYN_DROPPED: no crash, old contact released, new tap works',
              e.p.poll() is None and len(cs) == 2 and all(c['t1'] for c in cs), str(len(cs)))
    finally:
        e.stop()


@test
def t29_ghost_strength_30():
    e = Env('gms30', cfg={'GHOST': 'on', 'GHOSTMS': '30'})
    try:
        e.wait_grab()
        e.down(0, 600, 600); psleep(0.02); e.up(0)
        time.sleep(0.15)
        n0 = len(decode(e.lines())[0])
        t_down = e.down(0, 300, 300); psleep(0.05); e.up(0)
        time.sleep(0.2)
        cs, _ = decode(e.lines())
        check('ghost 30ms: 20ms phantom tap removed', n0 == 0, str(n0))
        check('ghost 30ms: 50ms tap kept', len(cs) == 1, str(len(cs)))
        if cs:
            lat = (cs[0]['t0'] - t_down) / 1000
            check('ghost 30ms: down delayed ~30ms', 28 <= lat <= 40, '%.1f ms' % lat)
    finally:
        e.stop()


@test
def t30_touch_during_verify_not_duplicated():
    e = Env('preverify', extra={'FAKE_ABSENT_N': '4'})
    try:
        time.sleep(0.3)
        e.down(0, 500, 500)              # finger lands while Android still sees the real screen
        e.drag(0, 500, 500, 520, 520, 200)
        time.sleep(3.0)
        check('no grab while finger is down', 'GRAB 1' not in e.lines())
        e.up(0)
        e.wait_grab(1, 5)
        cs, _ = decode(e.lines())
        check('touch made before grab is not re-sent through virtual screen', len(cs) == 0, str(len(cs)))
        e.down(0, 100, 100); psleep(0.05); e.up(0)
        time.sleep(0.2)
        check('after grab touches flow', len(decode(e.lines())[0]) == 1)
    finally:
        e.stop()


@test
def t31_quick_flick_released_fast():
    e = Env('flick')
    try:
        e.wait_grab()
        e.down(0, 540, 1800)
        e.drag(0, 540, 1800, 540, 1300, 150)   # 500 px in 150 ms, straight (scroll flick)
        t_up = e.up(0)
        time.sleep(0.3)
        cs, _ = decode(e.lines())
        check('flick: one contact', len(cs) == 1, str(len(cs)))
        if cs:
            rel = (cs[0]['t1'] - t_up) / 1000
            check('flick: released after ~TAP 20ms (not 80)', 15 <= rel <= 32, '%.1f ms' % rel)
        # re-touch soon after a flick must not be counted as a missed drop
        e.down(0, 540, 1450); psleep(0.1); e.up(0)
        time.sleep(2.6)
        st = e.cmd('stat')
        check('flick: counted, no false near-miss', 'Scroll cepat: 1 ' in st and 'Putus>jeda  : 0' in st, st)
    finally:
        e.stop()


@test
def t32_small_fast_push_keeps_full_hold():
    e = Env('push')
    try:
        e.wait_grab()
        e.down(0, 300, 1700)
        e.drag(0, 300, 1700, 380, 1640, 120)    # analog-sized push: 100 px in 120 ms
        t_up = e.up(0)
        time.sleep(0.3)
        cs, _ = decode(e.lines())
        if cs:
            rel = (cs[0]['t1'] - t_up) / 1000
            check('small fast push (analog-sized) keeps full HOLD ~80ms', 75 <= rel <= 95, '%.1f ms' % rel)
        else:
            check('small fast push produced a contact', False)
    finally:
        e.stop()


@test
def t33_flick_off_keeps_full_hold():
    e = Env('flickoff', cfg={'FLICK': '0'})
    try:
        e.wait_grab()
        e.down(0, 540, 1800)
        e.drag(0, 540, 1800, 540, 1300, 150)
        t_up = e.up(0)
        time.sleep(0.3)
        cs, _ = decode(e.lines())
        if cs:
            rel = (cs[0]['t1'] - t_up) / 1000
            check('FLICK=0: flick held full HOLD ~80ms', 75 <= rel <= 95, '%.1f ms' % rel)
        else:
            check('FLICK=0 produced a contact', False)
        check('status shows scroll cepat off', 'scroll cepat off' in e.cmd('status'))
    finally:
        e.stop()


@test
def t34_flick_that_stops_before_lift_keeps_hold():
    e = Env('flickstop')
    try:
        e.wait_grab()
        e.down(0, 540, 1800)
        e.drag(0, 540, 1800, 540, 1400, 120)
        psleep(0.12)                          # finger stops, then lifts: no fling
        t_up = e.up(0)
        time.sleep(0.3)
        cs, _ = decode(e.lines())
        if cs:
            rel = (cs[0]['t1'] - t_up) / 1000
            check('swipe that stopped before lift keeps full HOLD', 75 <= rel <= 95, '%.1f ms' % rel)
        else:
            check('stopped swipe produced a contact', False)
    finally:
        e.stop()


@test
def t35_charging_mode_on_off():
    e = Env('cas')
    try:
        e.wait_grab()
        t_down = e.down(0, 300, 300); psleep(0.02); e.up(0)
        time.sleep(0.15)
        cs, _ = decode(e.lines())
        check('cas: not charging -> 20ms tap passes', len(cs) == 1, str(len(cs)))
        if cs:
            lat = (cs[0]['t0'] - t_down) / 1000
            check('cas: not charging -> no down delay', lat < 5, '%.1f ms' % lat)
        e.plug()
        st = e.cmd('status')
        check('status: charging mode active', 'SEDANG DICAS -> aktif' in st and 'filter 30 ms' in st, st)
        e.down(0, 600, 600); psleep(0.02); e.up(0)              # 20 ms phantom while charging
        time.sleep(0.15)
        n1 = len(decode(e.lines())[0])
        check('cas: 20ms phantom removed while charging', n1 == 1, str(n1))
        t_down = e.down(0, 300, 900); psleep(0.07); e.up(0)     # real 70 ms tap
        time.sleep(0.2)
        cs, _ = decode(e.lines())
        check('cas: real 70ms tap kept', len(cs) == 2, str(len(cs)))
        if len(cs) == 2:
            lat = (cs[1]['t0'] - t_down) / 1000
            check('cas: down delayed ~30ms while charging', 28 <= lat <= 42, '%.1f ms' % lat)
        e.charge(0)
        e.wait(lambda: 'mode cas selesai' in e.logtxt(), 5, 'mode cas selesai')
        t_down = e.down(0, 300, 1500); psleep(0.02); e.up(0)
        time.sleep(0.15)
        cs, _ = decode(e.lines())
        check('cas: after unplug 20ms tap passes again', len(cs) == 3, str(len(cs)))
        if len(cs) == 3:
            lat = (cs[2]['t0'] - t_down) / 1000
            check('cas: after unplug no down delay', lat < 5, '%.1f ms' % lat)
        time.sleep(2.6)
        st = e.cmd('stat')
        check('stat: ghost removed while charging counted', '1 dibuang (1 saat dicas)' in st, st)
        check('status: not charging any more', 'tidak dicas' in e.cmd('status'))
    finally:
        e.stop()


@test
def t36_jumpy_ghost_vs_real_swipe():
    e = Env('casjump', cfg={'GHOST': 'on', 'GHOSTMS': '30'})
    try:
        e.wait_grab()
        # tanpa cas, filter ghost on: di v2.1 ghost yang melompat lolos karena dianggap "bergerak"
        e.down(0, 500, 500); psleep(0.004); e.move(0, 650, 520); psleep(0.004)
        e.move(0, 500, 510); psleep(0.004); e.up(0)
        time.sleep(0.15)
        n0 = len(decode(e.lines())[0])
        check('ghost on, not charging: jumping ghost removed', n0 == 0, str(n0))
        e.plug()
        e.down(0, 500, 1500); psleep(0.004); e.move(0, 650, 1520); psleep(0.004)
        e.move(0, 480, 1700); psleep(0.004); e.move(0, 640, 1650); psleep(0.004); e.up(0)
        time.sleep(0.15)
        n1 = len(decode(e.lines())[0])
        check('cas: jumping ghost removed', n1 == n0, '%d -> %d' % (n0, n1))
        t_down = e.down(0, 300, 1000)
        e.drag(0, 300, 1000, 300, 1200, 16, 4)                 # real swipe start: smooth, one direction
        psleep(0.05); e.up(0)
        time.sleep(0.25)
        cs, _ = decode(e.lines())
        check('cas: real swipe kept', len(cs) == n0 + 1, str(len(cs)))
        if len(cs) == n0 + 1:
            lat = (cs[-1]['t0'] - t_down) / 1000
            check('cas: smooth swipe confirmed early by movement (<22ms)', lat < 22, '%.1f ms' % lat)
    finally:
        e.stop()


@test
def t37_charging_spike_removed():
    e = Env('casspike')
    try:
        e.wait_grab()
        e.plug()
        e.down(0, 500, 1000)
        e.drag(0, 500, 1000, 560, 1000, 120)
        psleep(0.008); e.move(0, 900, 1600)                    # derau: loncat jauh satu frame
        psleep(0.008); e.move(0, 565, 1000)                    # balik ke posisi jari
        e.drag(0, 565, 1000, 600, 1000, 64)
        psleep(0.008); e.move(0, 600, 1300)                    # jari memang pindah lalu diam
        psleep(0.06); e.up(0)
        time.sleep(0.3)
        cs, _ = decode(e.lines())
        check('spike: one contact', len(cs) == 1, str(len(cs)))
        pts = cs[0]['pts'] if cs else []
        check('spike: jump to 900,1600 never sent', not any(x == 900 or y == 1600 for _, x, y in pts),
              str([p[1:] for p in pts if p[1] > 650]))
        hit = [p for p in pts if p[2] == 1300]
        check('spike: real move that stays is sent', bool(hit))
        if cs:
            check('spike: contact released normally', cs[0]['t1'] is not None)
        time.sleep(2.6)
        st = e.cmd('stat')
        check('stat: spike counted', 'Loncatan    : 1 posisi meloncat diredam' in st, st)
    finally:
        e.stop()


@test
def t38_charging_mode_off():
    e = Env('casoff', cfg={'CAS': '0'})
    try:
        e.wait_grab()
        e.charge(1)
        e.wait(lambda: e.state('chg') == '1', 3, 'chg=1 in state')
        t_down = e.down(0, 600, 600); psleep(0.02); e.up(0)
        time.sleep(0.15)
        cs, _ = decode(e.lines())
        check('cas off: 20ms tap passes while charging', len(cs) == 1, str(len(cs)))
        if cs:
            check('cas off: no down delay', (cs[0]['t0'] - t_down) / 1000 < 5)
        st = e.cmd('status')
        check('status: cas off but charging shown', 'Mode cas    : off' in st and 'sedang dicas' in st, st)
        check('no AKTIF log when cas off', 'mode cas AKTIF' not in e.logtxt())
    finally:
        e.stop()


@test
def t39_charging_reload_and_chip_info():
    e = Env('casreload', extra={'TOUCHFIX_CHGNODE': os.path.join(WORK, 'chip_node')})
    try:
        with open(os.path.join(WORK, 'chip_node'), 'w') as f:
            f.write('Charger Mode:On\nCharger Reg(0x8B):1\n')
        e.wait_grab()
        e.plug()
        st = e.cmd('status')
        check('status: chip charger mode shown', 'Chip layar  : mode charger ON (register 0x8B=1)' in st, st)
        with open(e.cfg, 'a') as f:
            f.write('CASMS=50\n')
        e.cmd('reload')
        e.wait(lambda: 'mode cas on (50 ms)' in e.logtxt(), 3, 'reload log')
        e.down(0, 600, 600); psleep(0.04); e.up(0)              # 40 ms: under the new 50 ms
        time.sleep(0.15)
        n = len(decode(e.lines())[0])
        check('cas 50ms: 40ms phantom removed', n == 0, str(n))
        with open(e.cfg, 'a') as f:
            f.write('CAS=0\n')
        e.cmd('reload')
        e.wait(lambda: 'Mode cas dimatikan lewat pengaturan' in e.logtxt(), 3, 'cas off log')
        e.down(0, 600, 900); psleep(0.02); e.up(0)
        time.sleep(0.15)
        n = len(decode(e.lines())[0])
        check('cas off by reload: 20ms tap passes', n == 1, str(n))
    finally:
        e.stop()


@test
def t40_zigzag_ghost_gets_extra_check():
    e = Env('zigzag', cfg={'GHOST': 'on', 'GHOSTMS': '20'})
    try:
        e.wait_grab()
        def zig(y, ms):
            t0 = e.down(0, 500, y)
            n = 0
            while (mono_us() - t0) / 1000 < ms:
                psleep(0.005)
                n += 1
                e.move(0, 650 if n % 2 else 500, y + (n % 3) * 10)
            e.up(0)
            return t0
        zig(500, 40)                                           # zig-zag 40 ms: lewat 20 ms tapi < 60 ms
        time.sleep(0.15)
        n0 = len(decode(e.lines())[0])
        check('zig-zag 40ms ghost removed (extra check up to 3x)', n0 == 0, str(n0))
        t_down = e.down(0, 300, 1000); psleep(0.04); e.up(0)   # tap diam 40 ms: asli
        time.sleep(0.15)
        cs, _ = decode(e.lines())
        check('still 40ms tap kept', len(cs) == 1, str(len(cs)))
        if cs:
            lat = (cs[0]['t0'] - t_down) / 1000
            check('still tap confirmed after GHOSTMS 20ms', 18 <= lat <= 32, '%.1f ms' % lat)
        t_down = zig(1500, 110)                                # zig-zag lama: akhirnya ditampilkan
        time.sleep(0.25)
        cs, _ = decode(e.lines())
        check('long zig-zag finally shown', len(cs) == 2, str(len(cs)))
        if len(cs) == 2:
            lat = (cs[1]['t0'] - t_down) / 1000
            check('long zig-zag shown after 3x GHOSTMS (~60ms)', 55 <= lat <= 80, '%.1f ms' % lat)
        # loncatan posisi juga diredam saat filter ghost on, walau tidak dicas
        e.down(0, 500, 1000)
        e.drag(0, 500, 1000, 560, 1000, 120)
        psleep(0.008); e.move(0, 900, 1600)
        psleep(0.008); e.move(0, 565, 1000)
        e.drag(0, 565, 1000, 600, 1000, 40)
        e.up(0)
        time.sleep(0.3)
        cs, _ = decode(e.lines())
        pts = [p for c in cs for p in c['pts']]
        check('ghost on: spike to 900,1600 never sent', not any(x == 900 or y == 1600 for _, x, y in pts))
    finally:
        e.stop()


@test
def t41_auto_learns_from_zigzag_ghosts():
    e = Env('autozig')
    try:
        e.wait_grab()
        for i in range(6):
            e.down(0, 300 + i * 100, 800)
            for n in range(1, 5):
                psleep(0.006)
                e.move(0, 300 + i * 100 + (150 if n % 2 else 0), 800 + n * 5)
            e.up(0)
            psleep(0.15)
        time.sleep(0.2)
        check('auto: activated by zig-zag ghosts', 'AKTIF otomatis' in e.logtxt(), e.logtxt()[-600:])
        n0 = len(decode(e.lines())[0])
        e.down(0, 500, 2200); psleep(0.004); e.up(0)
        time.sleep(0.15)
        n1 = len(decode(e.lines())[0])
        check('auto: blip filtered after activation', n1 == n0, '%d -> %d' % (n0, n1))
    finally:
        e.stop()


if __name__ == '__main__':
    shutil.rmtree(WORK, ignore_errors=True)
    only = sys.argv[1:]
    for name, fn in sorted((k, v) for k, v in globals().items() if k.startswith('t') and k[1:3].isdigit()):
        if only and not any(name.startswith(o) for o in only):
            continue
        fn()
    bad = [n for n, ok in RESULTS if not ok]
    print('\n%d checks, %d failed' % (len(RESULTS), len(bad)))
    for n in bad:
        print('  FAILED:', n)
    sys.exit(1 if bad else 0)
