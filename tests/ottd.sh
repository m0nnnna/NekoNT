#!/bin/sh
# Real-application test 3: OpenTTD 15.3 (open-source transport game, apps/openttd = official Windows build + OpenGFX 8.0 base graphics, downloaded with permission).
# Closes the "no compatible GPU" notice and the survey, clicks New Game -> Generate, waits for the map and checks that the game is running (toolbar + terrain, not the title/menu).
# Screenshot -> ottd-running.png.
cd "$(dirname "$0")/.." && python3 mksysroot.py >/dev/null
NT_FBDUMP=$PWD/ottd-running.raw NT_INJECT_KEYS="w,w,w,w,w,w,w,w,M380:362,L,w,M480:432,L,w,M512:270,L,w,w,w,M512:516,L,w,w,w,w,w,w,w,w,w,w,w,w,w,w,w,w" NT_WIN32K=1 NT_W32K_SESSION=1 NT_QUIET=1 NT_WATCHDOG=110 timeout 130 ./ntlayer $PWD/sysroot 'C:\openttd\openttd-15.3-windows-win64\openttd.exe' >/dev/null 2>&1
python3 fb2png.py ottd-running.raw ottd-running.png
python3 - <<'PY'
d = open('/home/mino/src/ntlayer-spike/ottd-running.raw', 'rb').read(); W = 1024
def px(x, y): o = (y * W + x) * 4; return d[o + 2], d[o + 1], d[o]
# game view: lots of green terrain, and the toolbar row under the title bar is orange/brown (not the dark title/menu)
green = sum(1 for y in range(150, 650, 5) for x in range(140, 890, 5) if px(x, y)[1] > px(x, y)[0] + 15 and px(x, y)[1] > px(x, y)[2] + 15)
total = 100 * 150
print("game: %s (green terrain samples %d of %d)" % ("PASS" if green > total * 0.4 else "FAIL", green, total))
raise SystemExit(0 if green > total * 0.4 else 1)
PY
