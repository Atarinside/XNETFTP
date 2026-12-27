#!/usr/bin/env python3
"""XNETFTP functional tests with Python's ftplib (passive mode, like FileZilla).

usage: test_ftp.py HOST [PORT] [--user U --pass P] [--big MB] [--quick]
"""
import ftplib, hashlib, io, os, random, sys, threading, time, argparse

ap = argparse.ArgumentParser()
ap.add_argument('host'); ap.add_argument('port', nargs='?', type=int, default=21)
ap.add_argument('--user', default='anonymous'); ap.add_argument('--pass', dest='pw', default='x@y')
ap.add_argument('--big', type=float, default=4.0); ap.add_argument('--quick', action='store_true')
ap.add_argument('--drive', default='C')
a = ap.parse_args()

failures = []
def check(cond, what):
    print(('  ok   ' if cond else '  FAIL ') + what, flush=True)
    if not cond: failures.append(what)

def connect():
    f = ftplib.FTP()
    f.connect(a.host, a.port, timeout=60)
    f.login(a.user, a.pw)
    return f

def md5(b): return hashlib.md5(b).hexdigest()

def upload(f, name, data):
    f.storbinary('STOR ' + name, io.BytesIO(data), blocksize=8192)

def download(f, name):
    out = io.BytesIO()
    f.retrbinary('RETR ' + name, out.write, blocksize=8192)
    return out.getvalue()

t0 = time.time()
f = connect()
print('welcome:', f.getwelcome())
check(f.sendcmd('SYST').startswith('215'), 'SYST')
feat = f.sendcmd('FEAT')
check('MLST' in feat and 'EPSV' in feat and 'SIZE' in feat, 'FEAT lists MLST/EPSV/SIZE')
check(f.pwd() == '/', 'PWD at /')
root = f.nlst()
check(a.drive in root, 'root lists drive %s (%s)' % (a.drive, root))
f.cwd('/' + a.drive)
check(f.pwd() == '/' + a.drive, 'CWD /' + a.drive)
try:
    f.mkd('NFTEST')
except ftplib.error_perm:
    pass
f.cwd('NFTEST')
check(f.pwd() == '/%s/NFTEST' % a.drive, 'MKD + CWD NFTEST')

# small files
small = b'Hello Falcon!\r\n' * 10
upload(f, 'SMALL.TXT', small)
check(download(f, 'SMALL.TXT') == small, 'small file round trip')
upload(f, 'EMPTY.DAT', b'')
check(download(f, 'EMPTY.DAT') == b'', 'empty file round trip')
check(f.size('SMALL.TXT') == len(small), 'SIZE')
check(f.sendcmd('MDTM SMALL.TXT').startswith('213 2'), 'MDTM')

# big file
size = int(a.big * 1024 * 1024)
big = random.Random(1).randbytes(size)
t = time.time(); upload(f, 'BIG.BIN', big); up = time.time() - t
t = time.time(); got = download(f, 'BIG.BIN'); down = time.time() - t
check(md5(got) == md5(big), 'big file %.1f MB round trip (up %.0f KB/s, down %.0f KB/s)'
      % (size / 1048576, size / 1024 / up, size / 1024 / down))

# resume (REST)
out = io.BytesIO()
f.retrbinary('RETR BIG.BIN', out.write, rest=size // 2)
check(out.getvalue() == big[size // 2:], 'REST resume download')
f.voidcmd('TYPE I')
conn = f.transfercmd('STOR PART.BIN')
conn.sendall(big[:100000]); conn.close(); f.voidresp()
f.sendcmd('REST 100000')
conn = f.transfercmd('STOR PART.BIN')
conn.sendall(big[100000:300000]); conn.close(); f.voidresp()
check(download(f, 'PART.BIN') == big[:300000], 'REST resume upload')
conn = f.transfercmd('APPE PART.BIN')
conn.sendall(b'XYZ'); conn.close(); f.voidresp()
check(f.size('PART.BIN') == 300003, 'APPE')

# listings
lines = []
f.retrlines('LIST', lines.append)
check(any('BIG.BIN' in l and str(size) in l for l in lines), 'LIST shows BIG.BIN with its size')
check(any(l.startswith('-rw') for l in lines), 'LIST unix format')
ml = dict((n, fa) for n, fa in f.mlsd())
check(ml.get('BIG.BIN', {}).get('size') == str(size) and ml['BIG.BIN']['type'] == 'file', 'MLSD file facts')
lines = []
f.retrlines('LIST SMALL.TXT', lines.append)
check(len(lines) == 1 and 'SMALL.TXT' in lines[0], 'LIST of a single file')
check(sorted(f.nlst()) == sorted(['BIG.BIN', 'SMALL.TXT', 'EMPTY.DAT', 'PART.BIN']), 'NLST')
check(f.sendcmd('MLST BIG.BIN').startswith('250'), 'MLST')

# EPSV
f.af = 2
f.sendcmd('EPSV') if False else None
r = f.sendcmd('EPSV')
check(r.startswith('229'), 'EPSV reply ' + r)
f.abort() if False else None
f.close()
f = connect(); f.cwd('/%s/NFTEST' % a.drive)

# rename / delete / errors
f.rename('SMALL.TXT', 'RENAMED.TXT')
check('RENAMED.TXT' in f.nlst() and 'SMALL.TXT' not in f.nlst(), 'RNFR/RNTO')
try:
    f.size('NOPE.TXT'); check(False, 'SIZE of a missing file fails')
except ftplib.error_perm:
    check(True, 'SIZE of a missing file fails (550)')
try:
    f.cwd('/Q'); check(False, 'CWD to a missing drive fails')
except ftplib.error_perm:
    check(True, 'CWD to a missing drive fails (550)')
f.cwd('..'); f.cwd('NFTEST')
check(f.pwd().endswith('/NFTEST'), 'CWD .. and back')

if not a.quick:
    # parallel sessions, like FileZilla's simultaneous transfers
    res = {}
    def worker(k):
        try:
            g = connect(); g.cwd('/%s/NFTEST' % a.drive)
            d = random.Random(k).randbytes(400_000 + k * 1000)
            upload(g, 'PAR%d.BIN' % k, d)
            res[k] = download(g, 'PAR%d.BIN' % k) == d
            g.quit()
        except Exception as e:
            res[k] = 'error %r' % e
    th = [threading.Thread(target=worker, args=(k,)) for k in range(3)]
    for x in th: x.start()
    for x in th: x.join()
    check(all(v is True for v in res.values()) and len(res) == 3, '3 parallel sessions %s' % res)
    for k in range(3): f.delete('PAR%d.BIN' % k)

    # a 5th connection beyond the 4 sessions is refused politely
    gs = [connect() for _ in range(3)]
    try:
        x = ftplib.FTP(); x.connect(a.host, a.port, timeout=10)
        check(False, '5th connection refused')
    except ftplib.error_temp as e:
        check('421' in str(e), '5th connection refused with 421')
    for g in gs: g.quit()

    # abort in the middle of a download
    conn = f.transfercmd('RETR BIG.BIN')
    conn.recv(10000); conn.close()
    try: f.voidresp()
    except ftplib.all_errors: pass
    check(f.sendcmd('NOOP').startswith('200'), 'session still works after a broken download')

for n in f.nlst(): f.delete(n)
f.cwd('..'); f.rmd('NFTEST')
check('NFTEST' not in f.nlst(), 'DELE all + RMD')
f.quit()
print('%d failure(s), %.1f s' % (len(failures), time.time() - t0))
sys.exit(1 if failures else 0)
