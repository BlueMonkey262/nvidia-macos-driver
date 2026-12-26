#!/usr/bin/env python3
"""volta_settings.sh in a scratch folder, with stand-ins for the system tools and for gpu-status, which notes what it is asked and can refuse."""
import os, pathlib, signal, subprocess, tempfile, time
SCRIPT = pathlib.Path(__file__).resolve().parent / "volta" / "volta_settings.sh"
with tempfile.TemporaryDirectory() as t:
    root = pathlib.Path(t); d = root / "Library/NullMoth/volta"; d.mkdir(parents=True); log = root / "log"; bad = root / "refuse"
    card = root / "card"
    card.write_text(f'''#!/bin/bash
[ $# = 0 ] || echo "$*" >> {log}
[ ! -e {bad} ] || {{ echo refused >&2; exit 1; }}
case "$1 $2" in "--power-limit default"|"--power-limit 250") echo "250 W (default)";; --power-limit*) echo "$2 W";; --boost*) echo "boost $2";; esac
''')
    card.chmod(0o755)
    # the desktop: sysctl reads files, the window server's process is in "ws", and "crash" gives it a new one at every look
    tools = root / "bin"; tools.mkdir(); mib = root / "mib"; mib.mkdir()
    for n, b in {"sysctl": f'cat {mib}/${{2#debug.}} 2>/dev/null', "pgrep": f'[ ! -e {root}/crash ] || echo $RANDOM$RANDOM > {root}/ws; cat {root}/ws 2>/dev/null',
                 "sleep": f'[ ! -e {root}/slow ] || exec /usr/bin/sleep 0.05; exec /usr/bin/sleep 0.001', "logger": ":", "caffeinate": ":", "sync": ":"}.items():
        (tools / n).write_text(f"#!/bin/bash\n{b}\n"); (tools / n).chmod(0o755)
    script = root / "s.sh"; script.write_text(SCRIPT.read_text().replace("PATH=/usr/bin:/bin:", f"PATH={tools}:/usr/bin:/bin:", 1))
    tries = d / "desktop-tries"
    def desktop(iop="1", good="50", blank="3", ws="100"):
        for k, v in dict(nvaccel_iop=iop, nvaccel_iop_ok=good, nvaccel_iop_blank=blank).items(): (mib / k).write_text(v)
        (root / "ws").write_text(ws)
    def run(*a, ok=True):
        r = subprocess.run(["bash", script, *a], env={**os.environ, "NULLMOTH_SETTINGS_ROOT": t, "NULLMOTH_SETTINGS_CARD": str(card)}, capture_output=True, text=True)
        assert (r.returncode == 0) == ok, (a, r)
        return r.stdout.strip()
    def asked():
        s = log.read_text().split("\n")[:-1] if log.exists() else []; log.write_text(""); return s
    conf = root / "usr/local/etc/nvencvt.conf"
    run("run"); assert asked() == []                                      # nothing kept: the card is left alone
    assert run("power-limit", "180") == "180 W" and (d / "power-limit").read_text() == "180\n"
    run("set", "boost", "off"); assert (d / "boost-off").exists(); asked()
    run("run"); assert asked() == ["--power-limit 180", "--boost off"]
    bad.touch(); run("power-limit", "200", ok=False); run("set", "boost", "on", ok=False); bad.unlink()
    assert (d / "power-limit").read_text() == "180\n" and (d / "boost-off").exists()   # a refused change is not kept
    run("power-limit", "default"); run("set", "boost", "on"); assert not (d / "power-limit").exists() and not (d / "boost-off").exists()
    run("set", "h264_encoder", "off"); conf.write_text(conf.read_text() + "NVENCVT_OTHER=2\n"); run("set", "video_decoder", "off"); run("set", "h264_encoder", "on")
    assert conf.read_text() == "NVENCVT_OTHER=2\nNVENCVT_NO_DEC=1\n"
    knobs = root / "Library/GPUBundles/nvmtl/nvrm610.conf"; knobs.parent.mkdir(parents=True)
    old = "NVK_HOST_IMPORT=1\nNVMTL_FPS_ADAPT=0\n"; knobs.write_text(old)
    for _ in range(2): assert run("set", "frame_limit", "on") == "frame_limit on" and knobs.read_text().count("NVMTL_FPS_ADAPT=1\n") == 1   # twice leaves one line
    assert knobs.read_text().startswith("NVK_HOST_IMPORT=1\n# --- my settings") and "ADAPT=0" not in knobs.read_text()
    run("set", "frame_limit", "off"); assert "ADAPT" not in knobs.read_text() and knobs.read_text().startswith("NVK_HOST_IMPORT=1\n")
    # starts that end without a working login window
    desktop(iop="0"); run("run"); assert not tries.exists()                # the card did not take the desktop: nothing to judge
    desktop(); run("run"); assert tries.read_text() == "0\n"
    desktop(good="3"); run("run"); assert tries.read_text() == "1\n"       # only black frames
    desktop(); (root / "crash").touch(); run("run"); assert tries.read_text() == "2\n"; (root / "crash").unlink()
    desktop(); assert "macOS draws" in run("run") and tries.read_text() == "2\n"      # off until it is repaired
    run("retry"); assert tries.read_text() == "0\n"; run("run"); assert tries.read_text() == "0\n"
    tries.write_text("1\n"); run("run"); assert tries.read_text() == "0\n"            # failures count only in a row
    for good, left in (("50", "0\n"), ("3", "1\n")):                     # a restart while the start is being judged
        desktop(good=good); (root / "slow").touch()
        p = subprocess.Popen(["bash", script, "run"], env={**os.environ, "NULLMOTH_SETTINGS_ROOT": t, "NULLMOTH_SETTINGS_CARD": str(card)}, stdout=subprocess.DEVNULL)
        for _ in range(100):
            if tries.read_text() == "1\n": break
            time.sleep(0.01)
        time.sleep(0.1); p.send_signal(signal.SIGTERM); p.wait(5); assert tries.read_text() == left, (good, tries.read_text())
        tries.write_text("0\n"); (root / "slow").unlink()
    run("set", "nothing", "on", ok=False); run("set", "boost", "maybe", ok=False)
    run("install"); assert (d / "volta_settings.sh").exists(); run("remove"); assert not (d / "volta_settings.sh").exists()
print("PASS")
