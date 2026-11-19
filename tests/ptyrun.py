# usage: python3 tests/ptyrun.py "line1|line2|..." ./ntlayer <sysroot> C:\windows\system32\cmd.exe  -- runs ntlayer on a pty, types one line every 1.5 s, prints the output
import os, pty, sys, time, select
# run argv in a pty, feed lines (one per second), print everything the child writes
argv = sys.argv[2:]; lines = sys.argv[1].encode().decode('unicode_escape').split('|')
pid, fd = pty.fork()
if pid == 0:
    os.environ['NT_QUIET'] = '1'; os.execv(argv[0], argv)
out = b''; t0 = time.time(); i = 0; last = t0
while time.time() - t0 < 25:
    r, _, _ = select.select([fd], [], [], 0.2)
    if r:
        try: d = os.read(fd, 4096)
        except OSError: break
        if not d: break
        out += d
    if i < len(lines) and time.time() - last > 1.5:
        os.write(fd, (lines[i] + '\n').encode()); i += 1; last = time.time()
    try:
        p, st = os.waitpid(pid, os.WNOHANG)
        if p: break
    except ChildProcessError: break
sys.stdout.write(out.decode(errors='replace').replace('\r', ''))
