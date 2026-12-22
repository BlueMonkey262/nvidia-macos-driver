#!/usr/bin/env python3
"""plugin/nvmtl_host_alias.h: the copies stay valid after the app unmaps the memory it lent (macOS only: it uses mach_vm).

usage: test_host_alias.py"""
import pathlib, shutil, subprocess, sys, tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
if sys.platform != 'darwin' or not shutil.which('clang'):
    print('skipped: needs macOS and clang'); sys.exit(0)
with tempfile.TemporaryDirectory() as d:
    exe = pathlib.Path(d, 't')
    subprocess.run(['clang', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-I', ROOT / 'plugin', ROOT / 'tools/host_alias_check.c', '-o', exe], check=True)
    sys.exit(subprocess.run([exe]).returncode)
