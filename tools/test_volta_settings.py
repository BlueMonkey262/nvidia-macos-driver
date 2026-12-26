#!/usr/bin/env python3
"""volta_settings.sh in a scratch folder, with a stand-in for gpu-status that notes what it is asked and can refuse."""
import os, pathlib, subprocess, tempfile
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
    def run(*a, ok=True):
        r = subprocess.run(["bash", SCRIPT, *a], env={**os.environ, "NULLMOTH_SETTINGS_ROOT": t, "NULLMOTH_SETTINGS_CARD": str(card)}, capture_output=True, text=True)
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
    run("set", "nothing", "on", ok=False); run("set", "boost", "maybe", ok=False)
    run("install"); assert (d / "volta_settings.sh").exists(); run("remove"); assert not (d / "volta_settings.sh").exists()
print("PASS")
