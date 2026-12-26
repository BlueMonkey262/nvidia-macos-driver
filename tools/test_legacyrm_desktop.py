#!/usr/bin/env python3
"""package/legacyrm/legacyrm_desktop.sh, run against stand-in system tools: when it restarts the login window, and when not.

usage: test_legacyrm_desktop.py"""
import os, pathlib, subprocess, sys, tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
SCRIPT = ROOT / 'package/legacyrm/legacyrm_desktop.sh'
fails = 0

SYSCTL = r'''
f="$T/sys/${2%%=*}"
case $1 in
  -n) cat "$f" 2>/dev/null || exit 1;;
  -w) echo "$2" >> "$T/writes"; [ -e "$f" ] || exit 1
      case ${2%%=*} in debug.nvaccelfb) [ -e "$T/no_screen" ] || echo 1 > "$f";;
        debug.nvrml_power_limit) [ "${2#*=}" -ge 125000 ] && [ "${2#*=}" -le 250000 ] && echo "${2#*=}" > "$f";; *) echo "${2#*=}" > "$f";; esac;;
esac'''


def run(tries=None, user='root', dock=False, sysctls=None, no_screen=False, crash=False, login_at_kill=False, frames='5', blank='1', cmd='run', logout=False, term=False, crash_loop=False, late=0, kept=None, more=(), video=None, noboost=False, knobs=None):
    with tempfile.TemporaryDirectory() as d:
        t = pathlib.Path(d); (t / 'bin').mkdir(); (t / 'sys').mkdir()
        keep = t / 'root/Library/NullMoth/legacyrm'; keep.mkdir(parents=True); (t / 'root/Library/LaunchDaemons').mkdir()
        base = {'nmhybrid': '1', 'nvaccelfb': '0', 'nvrmfb_agdc_k5': '0', 'nvrmfb_agdc': '0', 'nvaccel_iop': '0', 'nvaccel_iop_ok': frames, 'nvaccel_iop_blank': blank}
        base.update(sysctls or {})
        for k, v in base.items():
            if v is not None: (t / 'sys' / f'debug.{k}').write_text(v + '\n')
        if no_screen: (t / 'no_screen').touch()
        if dock: (t / 'dock').touch()
        if logout: (t / 'logout').touch()
        if term: (t / 'term').touch()
        if crash_loop: (t / 'crash').touch()
        if late: (t / 'late').write_text(str(late))
        if kept is not None: (keep / 'power-limit').write_text(kept + '\n')
        conf = t / 'root/usr/local/etc/nvencvt.conf'
        if video is not None: conf.parent.mkdir(parents=True); conf.write_text(video)
        plug = t / 'root/Library/GPUBundles/nvmtl/nvrm610.conf'; plug.parent.mkdir(parents=True)
        if knobs is not None: plug.write_text(knobs)
        if noboost: (keep / 'boost-off').touch()
        if tries is not None: (keep / 'desktop-tries').write_text(tries + '\n')
        (t / 'user').write_text(user + '\n'); (t / 'ws').write_text('100\n')
        kill = 'echo killed >> "$T/kills"; echo 200 > "$T/ws"' + ('; touch "$T/crash"' if crash else '') + ('; touch "$T/dock"' if login_at_kill else '')
        tools = {'sysctl': SYSCTL, 'sleep': '[ -e "$T/late" ] && { echo x >> "$T/late_naps"; [ "$(wc -l < "$T/late_naps")" -lt "$(cat "$T/late")" ] || echo 50 > "$T/sys/debug.nvaccel_iop_ok"; }; [ -e "$T/term" ] && { echo x >> "$T/naps"; [ "$(wc -l < "$T/naps")" -ge 10 ] && { : > "$T/ws"; kill -TERM $PPID; exec /usr/bin/sleep 3; }; }; if [ -e "$T/logout" ]; then echo root > "$T/user"; [ -e "$T/dock" ] && mv "$T/dock" "$T/gone"; mv "$T/logout" "$T/out"; elif [ -e "$T/dock" ] || [ "$(cat "$T/user")" != root ]; then exec /bin/sleep 0.2; fi; [ -e "$T/crash" ] && echo $RANDOM$RANDOM > "$T/ws"; :', 'logger': ':', 'sync': ':', 'launchctl': ':',
                 'stat': 'cat "$T/user"', 'killall': kill,
                 'pgrep': 'case $* in *Dock) [ -e "$T/dock" ];; *WindowServer) cat "$T/ws";; esac'}
        for n, b in tools.items():
            p = t / 'bin' / n; p.write_text('#!/bin/bash\n' + b + '\n'); p.chmod(0o755)
        s = t / 's.sh'; s.write_text(SCRIPT.read_text().replace('PATH=/usr/bin:/bin:/usr/sbin:/sbin;', f'PATH={t}/bin:/usr/bin:/bin;', 1))
        stays = (dock or user != 'root') and not logout
        r = subprocess.run((['timeout', '2'] if stays else []) + ['bash', str(s), cmd, *more], capture_output=True, text=True, timeout=90,
                           env={**os.environ, 'T': str(t), 'NULLMOTH_DESKTOP_ROOT': str(t / 'root'), 'NULLMOTH_DESKTOP_WAIT': '3'})
        rd = lambda p: p.read_text() if p.exists() else ''
        return dict(boost=rd(t / 'sys/debug.nvrml_boost').strip(), noboost=(keep / 'boost-off').exists(), video=rd(conf).splitlines(), knobs=rd(plug).splitlines(), power=rd(t / 'sys/debug.nvrml_power_limit').strip(), kept=rd(keep / 'power-limit').strip(), err=r.stderr, rc='waiting' if r.returncode == 124 else r.returncode, out=r.stdout, kills=rd(t / 'kills').count('killed'), tries=rd(keep / 'desktop-tries').strip(), writes=rd(t / 'writes').split(),
                    plist=(t / 'root/Library/LaunchDaemons/com.nullmoth.legacyrm-desktop.plist').exists())


def arm(name, ok, r):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name + ('' if ok else f'  {r}')); fails += not ok


r = run(); arm('a good start restarts the login window once and clears the count', r['kills'] == 1 and r['tries'] == '0' and 'draws the desktop' in r['out'], r)
r = run(blank='5'); arm('frames that are all one colour do not count as a working desktop', r['tries'] == '1' and 'did not settle' in r['out'], r)
want = ['debug.nvaccelfb=1', 'debug.nvaccelfb=4', 'debug.nvrmfb_agdc_k5=1', 'debug.nvrmfb_agdc=1', 'debug.nvaccel_iop=1']
arm('the switches are written in order', r['writes'] == want, r)
for how in (dict(user='someone'), dict(dock=True)):
    r = run(**how); arm(f'logged in and staying ({how}): nothing is touched', r['rc'] == 'waiting' and r['kills'] == 0 and not r['writes'], r)
    r = run(logout=True, **how); arm(f'logged in, then out ({how}): the card takes over once', r['kills'] == 1 and r['tries'] == '0', r)
r = run(sysctls={'nmhybrid': None}); arm('no NVAccel: gives up without a change', r['kills'] == 0 and not r['writes'] and r['rc'] == 0, r)
r = run(sysctls={'nmhybrid': '0'}); arm('nmhybrid off: gives up without a change', r['kills'] == 0 and not r['writes'], r)
r = run(no_screen=True); arm('no screen taken: the login window is left alone', r['kills'] == 0, r)
r = run(sysctls={'nvrmfb_agdc': None}); arm('no control object: the login window is left alone', r['kills'] == 0, r)
r = run(sysctls={'nvaccel_iop': None}); arm('no display path: the login window is left alone', r['kills'] == 0, r)
r = run(crash=True); arm('a login window that keeps restarting is counted', r['kills'] == 1 and r['tries'] == '1', r)
r = run(tries='1', frames='0'); arm('no frames is counted too', r['kills'] == 1 and r['tries'] == '2', r)
r = run(tries='2'); arm('after two failures it stays off', r['kills'] == 0 and not r['writes'] and r['tries'] == '2', r)
r = run(tries='1', login_at_kill=True, frames='0'); arm('a login during the check counts as working', r['tries'] == '0', r)
held = {'nvrml_hold': '1'}
for n in (30, 100):
    r = run(sysctls=held, late=n, frames='0'); arm(f'a first picture after {n} rounds still counts as working', r['tries'] == '0' and 'draws the desktop' in r['out'], r)
r = run(sysctls=held, late=200, frames='0'); arm('a first picture after 200 rounds is too late', r['tries'] == '1' and 'did not settle' in r['out'], r)
r = run(crash_loop=True, frames='0'); arm('a login window that keeps restarting gets no extra time', r['tries'] == '1', r)
r = run(sysctls=held); arm('held back: the switches, then the release, and no restart', r['kills'] == 0 and r['writes'] == want + ['debug.nvrml_hold=0'] and r['tries'] == '0', r)
r = run(sysctls=held, dock=False, frames='0'); arm('held back: a login window without frames is counted', r['kills'] == 0 and r['tries'] == '1', r)
r = run(sysctls=held, crash=False, tries='2'); arm('held back after two failures: only the release', r['writes'] == ['debug.nvrml_hold=0'] and r['tries'] == '2', r)
r = run(sysctls=held, no_screen=True); arm('held back and no screen: released, nothing restarted', r['kills'] == 0 and r['writes'][-1] == 'debug.nvrml_hold=0', r)
r = run(sysctls=held, tries='1', term=True); arm('shut down during the check, with a picture: counts as working', r['tries'] == '0' and 'shut down' in r['out'], r)
r = run(sysctls=held, tries='1', term=True, crash_loop=True); arm('shut down during a crash loop: stays counted', r['tries'] == '2', r)
r = run(sysctls=held, tries='1', term=True, frames='1'); arm('shut down during the check, without a picture: stays counted', r['tries'] == '2', r)
r = run(tries='junk'); arm('an unreadable count is taken as none', r['kills'] == 1, r)
r = run(tries='2', cmd='retry'); arm('retry clears the count', r['tries'] == '0' and r['kills'] == 0, r)
r = run(tries='2', cmd='install'); arm('install clears the count, writes the plist and restarts nothing', r['plist'] and r['tries'] == '0' and r['kills'] == 0, r)
card = {'nvrml_power_limit': '250000', 'nvrml_status': 'v=1 load=0 mwmin=125000 mwdef=250000 mwmax=250000'}
def power(*more, **how): return run(cmd='power-limit', more=more, **{'sysctls': card, **how})
r = power('180'); arm('a power limit is set and kept', r['rc'] == 0 and r['power'] == '180000' and r['kept'] == '180', r)
for w in ('250', 'default'):
    r = power(w, kept='180', sysctls={**card, 'nvrml_power_limit': '180000'}); arm(f'{w}: the default is set and nothing is kept', r['rc'] == 0 and r['power'] == '250000' and r['kept'] == '', r)
r = power('300', kept='180'); arm('a limit that the card refuses is an error and changes nothing', r['rc'] == 1 and r['power'] == '250000' and r['kept'] == '180' and '300 W' in r['err'], r)
for w in ('', '-5', '1x', '9999999', '$(id)'):
    r = power(w); arm(f'"{w}" is no power limit', r['rc'] == 1 and r['power'] == '250000' and r['kept'] == '' and not r['writes'], r)
r = power('180', sysctls={}); arm('a card without a limit says so', r['rc'] == 1 and 'cannot be changed' in r['err'] and r['kept'] == '', r)
r = run(sysctls={**card, **held}, kept='180'); arm('the kept limit is set at the start, and the desktop starts as always', r['power'] == '180000' and r['tries'] == '0' and r['writes'][1:] == want + ['debug.nvrml_hold=0'], r)
for w in ('x', '', '300'):
    r = run(sysctls={**card, **held}, kept=w); arm(f'a kept limit "{w}" that is no good does not hold up the start', r['power'] == '250000' and r['tries'] == '0', r)
def switch(*more, **how): return run(cmd='set', more=more, **how)
r = switch('hevc_encoder', 'off'); arm('an encoder is turned off, also without a settings file', r['rc'] == 0 and r['video'] == ['NVENCVT_NO_HEVC=1'], r)
mine = '# mine\nNVENCVT_NO_HEVC=1\nNVDEC_SYNC=1\n'
r = switch('h264_encoder', 'off', video=mine); arm('other lines of the settings file stay', r['video'] == mine.splitlines() + ['NVENCVT_NO_H264=1'], r)
r = switch('hevc_encoder', 'off', video=mine); arm('turned off twice is one line', r['video'] == ['# mine', 'NVDEC_SYNC=1', 'NVENCVT_NO_HEVC=1'], r)
r = switch('hevc_encoder', 'on', video=mine); arm('and on again', r['rc'] == 0 and r['video'] == ['# mine', 'NVDEC_SYNC=1'], r)
r = switch('video_decoder', 'on', video='NVENCVT_NO_DEC=1\n'); arm('the last line can go', r['rc'] == 0 and r['video'] == [], r)
for bad in (('x', 'on'), ('hevc_encoder', 'maybe'), ('hevc_encoder',), ()):
    r = switch(*bad, video=mine); arm(f'{bad} is refused and changes nothing', r['rc'] == 1 and r['video'] == mine.splitlines(), r)
a, z, on = '# --- my settings, kept on update ---', '# --- end my settings ---', 'NVMTL_FPS_ADAPT=1'
r = switch('frame_limit', 'on'); arm('the frame rate limit is turned on, also without a settings file', r['rc'] == 0 and r['knobs'] == [a, on, z] and not r['video'], r)
ship = 'NVMTL_RES2_WS=1\nNVMTL_FPS_LIMIT=0\n'
r = switch('frame_limit', 'on', knobs=ship); arm('the shipped lines stay above it', r['knobs'] == ship.splitlines() + [a, on, z], r)
own = f'{ship}{a}\nNVMTL_CARD=1\n{on}\n{z}\n'
r = switch('frame_limit', 'on', knobs=own); arm('turned on twice is one line in the block that is there', r['knobs'] == own.splitlines(), r)
r = switch('frame_limit', 'off', knobs=own); arm('turned off, the other settings stay', r['rc'] == 0 and r['knobs'] == ship.splitlines() + [a, 'NVMTL_CARD=1', z], r)
r = switch('frame_limit', 'maybe', knobs=own); arm('the frame rate limit needs on or off', r['rc'] == 1 and r['knobs'] == own.splitlines(), r)
b = {'nvrml_boost': '1'}
r = switch('boost', 'off', sysctls=b); arm('boost off is set and kept', r['rc'] == 0 and r['boost'] == '0' and r['noboost'] and not r['video'], r)
r = switch('boost', 'on', sysctls={'nvrml_boost': '0'}, noboost=True); arm('boost on again', r['rc'] == 0 and r['boost'] == '1' and not r['noboost'], r)
r = switch('boost', 'off'); arm('a card without the switch says so', r['rc'] == 1 and not r['noboost'] and r['err'], r)
r = switch('boost', '', sysctls=b); arm('boost needs on or off', r['rc'] == 1 and r['boost'] == '1' and not r['noboost'], r)
r = run(sysctls={**b, **held}, noboost=True); arm('boost off is set again at the start', r['boost'] == '0' and r['tries'] == '0', r)
r = run(sysctls={**b, **held}); arm('and left alone otherwise', r['boost'] == '1' and r['writes'] == want + ['debug.nvrml_hold=0'], r)
print(f'{fails} failed'); sys.exit(1 if fails else 0)
