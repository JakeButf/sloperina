"""Build and run the hookshot snapshot host tests; no game process required."""
import argparse
import os
from pathlib import Path
import subprocess

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--cc', default='gcc')
args = parser.parse_args()
out = root / 'obj' / 'tests'
out.mkdir(parents=True, exist_ok=True)
exe = out / ('hsmem.exe' if os.name == 'nt' else 'hsmem')
env = os.environ.copy()
if Path(args.cc).is_absolute():
    env['PATH'] = str(Path(args.cc).parent) + os.pathsep + env.get('PATH', '')
subprocess.run([args.cc, '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror',
                '-Wno-unused-parameter', '-Isrc/ootgz', 'tests/hsmem.c', '-o', str(exe)],
               cwd=root, env=env, check=True)
subprocess.run([str(exe)], cwd=root, env=env, check=True)
