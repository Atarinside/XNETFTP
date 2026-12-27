#!/usr/bin/env python3
"""XNETFTP - what FileZilla does with a whole drive: one connection lists the
folders while two others fetch many files.  usage: test_many.py HOST"""
import ftplib, random, socket, sys, threading, time, io
host = sys.argv[1]
def conn():
    f = ftplib.FTP(); f.connect(host, 21, timeout=30); f.login(); f.voidcmd('TYPE I'); return f
f = conn(); f.cwd('/C')
try: f.mkd('MANY')
except ftplib.error_perm: pass
f.cwd('MANY')
small = {'S%02d.DAT' % i: random.Random(i).randbytes(300 + i * 40) for i in range(40)}
big = {'BIG%d.DAT' % i: random.Random(99 + i).randbytes(400000) for i in range(2)}
for n, d in {**small, **big}.items(): f.storbinary('STOR ' + n, io.BytesIO(d))
stop = False; bad = []; speeds = []
def fetch(g, name):
    """like Windows: acknowledge every second segment, or after a delay"""
    out = []; c = g.transfercmd('RETR ' + name)
    while True:
        c.setsockopt(socket.IPPROTO_TCP, socket.TCP_QUICKACK, 0)
        b = c.recv(65536)
        if not b: break
        out.append(b)
    c.close(); g.voidresp()
    return b''.join(out)
def lister():
    g = conn(); n = 0
    while not stop: list(g.mlsd('/C/MANY')); n += 1; time.sleep(0.05)
    print('listings:', n); g.quit()
def getter(k):
    g = conn(); g.cwd('/C/MANY')
    for n, d in list(small.items())[k::2] + [('BIG%d.DAT' % k, big['BIG%d.DAT' % k])]:
        t = time.time(); got = fetch(g, n); t = time.time() - t
        if got != d: bad.append(n)
        if n.startswith('BIG'): speeds.append(len(d) / 1024 / t)
    g.quit()
l = threading.Thread(target=lister); l.start()
t0 = time.time(); th = [threading.Thread(target=getter, args=(k,)) for k in (0, 1)]
[x.start() for x in th]; [x.join() for x in th]; stop = True; l.join()
print('%.1f s, big files %s KB/s, damaged: %s' % (time.time() - t0, [round(s) for s in speeds], bad))
for n in f.nlst(): f.delete(n)
f.cwd('..'); f.rmd('MANY'); f.quit()
sys.exit(bool(bad))
