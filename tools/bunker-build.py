#!/usr/bin/env python3
"""bunker-build.py - regenerate the pictures inside examples/games/bunker/MAIN.FAS and build out/games/BUNKER.ADP.
   python3 tools/bunker-build.py"""
import subprocess, sys, os
root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
art = subprocess.run([sys.executable, os.path.join(root, "tools", "bunker-art.py")], capture_output=True, text=True, check=True).stdout
p = os.path.join(root, "examples", "games", "bunker", "MAIN.FAS")
s = open(p).read()
a = s.index("# ---- ART BEGIN (generated) ----\n") + len("# ---- ART BEGIN (generated) ----\n")
b = s.index("# ---- ART END ----")
open(p, "w").write(s[:a] + art + s[b:])
os.makedirs(os.path.join(root, "out", "games"), exist_ok=True)
subprocess.run([sys.executable, os.path.join(root, "tools", "adp-build.py"), os.path.join(root, "examples", "games", "bunker"),
                "-o", os.path.join(root, "out", "games", "BUNKER.ADP"), "--quiet"], check=True)
print("built out/games/BUNKER.ADP")
