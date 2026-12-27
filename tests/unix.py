# Unix socket semantics around a server that accepts late or never. Runs in the
# guest; the output must be the same on real Linux.
import os, select, socket, struct, tempfile, threading, time
d = tempfile.mkdtemp()
def cred(s):
    pid, uid, gid = struct.unpack('iii', s.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
    return pid == os.getpid(), uid == os.getuid()
def events(s):
    p = select.poll(); p.register(s, select.POLLIN | select.POLLOUT | select.POLLRDHUP); return p.poll(0)[0][1]
for kind in socket.SOCK_STREAM, socket.SOCK_SEQPACKET:
    path = f'{d}/s{int(kind)}'
    l = socket.socket(socket.AF_UNIX, kind); l.bind(path); l.listen(5); l.setblocking(False)
    c = socket.socket(socket.AF_UNIX, kind); c.connect(path)
    print('connected', cred(c), events(c))
    c.send(b'early'); r, w = os.pipe(); socket.send_fds(c, [b'fd'], [w]); os.close(w)
    s, _ = l.accept(); print('blocking', os.get_blocking(s.fileno()), cred(s))
    print(s.recv(5), end=' '); m, fds, _, _ = socket.recv_fds(s, 10, 1); print(m, len(fds))
    os.write(fds[0], b'through'); print(os.read(r, 10))
    s.send(b'back'); print(c.recv(10)); s.close(); print('closed', c.recv(10), events(c))
    c = socket.socket(socket.AF_UNIX, kind); c.connect(path); c.send(b'bye'); c.close()
    s, _ = l.accept(); print('gone', cred(s), s.recv(10), s.recv(10), events(s)); s.close()
    c = socket.socket(socket.AF_UNIX, kind); c.connect(path); l.close(); print('hung up', events(c) & select.POLLHUP)
    try: socket.socket(socket.AF_UNIX, kind).connect(path)
    except OSError as e: print(e)
    # many clients racing one non-blocking server
    path += 'n'; l = socket.socket(socket.AF_UNIX, kind); l.bind(path); l.listen(100); l.setblocking(False); got = []
    def client(n):
        for i in range(50):
            c = socket.socket(socket.AF_UNIX, kind); c.connect(path); c.send(b'%04d' % (n * 50 + i)); got.append(c.recv(4)); c.close()
    ts = [threading.Thread(target=client, args=(n,)) for n in range(8)]
    for t in ts: t.start()
    seen = []
    while len(seen) < 400:
        select.select([l], [], [])
        try: s, _ = l.accept()
        except BlockingIOError: continue
        m = s.recv(4); seen.append(m); s.send(m); s.close()
    for t in ts: t.join()
    print(len(set(seen)), sorted(seen) == sorted(got))
u = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM); u.bind(d + '/d')
c = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM); c.connect(d + '/d'); c.send(b'datagram'); print(u.recv(20))
