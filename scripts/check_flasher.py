#!/usr/bin/env python3
"""Syntax-check the inline scripts of the web flasher (flasher/index.html) and the
miner's web UI (main/web/index.html) with node --check.

One stray quote in a script stops all of it: the flasher then shows no boards, the
web UI no data. This catches that before a build or a release ships it.
"""
import json
import os
import re
import subprocess
import sys
import tempfile

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
pages = ['flasher/index.html', 'main/web/index.html']

bad = 0
for rel in pages:
    html = open(os.path.join(root, rel), encoding='utf-8').read()
    for i, (attrs, body) in enumerate(re.findall(r'<script(?![^>]*\bsrc=)([^>]*)>(.*?)</script>', html, re.S)):
        ext = '.mjs' if 'module' in attrs else '.js'
        fname = None
        try:
            with tempfile.NamedTemporaryFile('w', suffix=ext, delete=False, encoding='utf-8') as f:
                fname = f.name
                f.write(body)
            r = subprocess.run(['node', '--check', fname], capture_output=True, text=True)
        finally:
            if fname and os.path.exists(fname):
                os.unlink(fname)
        if r.returncode:
            bad += 1
            print(f'{rel} script {i}:\n{r.stderr}', file=sys.stderr)

# Validate flasher manifests and every board TOML via tools/gen_board.py
flasher_dir = os.path.join(root, 'flasher')
for name in sorted(os.listdir(flasher_dir)):
    if not (name.startswith('manifest-') and name.endswith('.json')):
        continue
    try:
        m = json.load(open(os.path.join(flasher_dir, name), encoding='utf-8'))
        if not isinstance(m, dict) or 'name' not in m or not m.get('builds'):
            raise ValueError('missing name or builds')
    except Exception as e:
        bad += 1
        print(f'flasher/{name}: {e}', file=sys.stderr)

boards_dir = os.path.join(root, 'boards')
gen_script = os.path.join(root, 'tools', 'gen_board.py')
with tempfile.TemporaryDirectory() as tmp:
    for name in sorted(os.listdir(boards_dir)):
        if not name.endswith('.toml'):
            continue
        r = subprocess.run([sys.executable, gen_script, os.path.join(boards_dir, name), tmp],
                           capture_output=True, text=True)
        if r.returncode:
            bad += 1
            print(f'boards/{name}: {r.stderr or r.stdout}', file=sys.stderr)

print('page scripts & boards:', 'broken' if bad else 'ok')
sys.exit(1 if bad else 0)
