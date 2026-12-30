"""sp12-nfc without a reader: who gets a touch, and how often. Usage: test-nfc.py <sp12-nfc>"""
import errno, importlib.machinery, importlib.util, json, os, signal, socket, sys, tempfile, threading
sys.dont_write_bytecode = True
loader = importlib.machinery.SourceFileLoader("nfc", sys.argv[1])
n = importlib.util.module_from_spec(importlib.util.spec_from_loader("nfc", loader))
loader.exec_module(n)
run = tempfile.TemporaryDirectory()
n.SOCK_PATH, n.EXCHANGE_PATH, n.LAST_PATH = (os.path.join(run.name, x) for x in ("events", "exchange", "last"))
n.log = lambda *a: None
AID = "F05742554D5001"


class Kernel:
    fam, pending, stuck = 1, [], True

    def request(self, fam, cmd, payload=b"", dump=False):
        if cmd == n.CMD_GET_TARGET:
            return 0, [{n.ATTR_TARGET_INDEX: b"\1\0\0\0", n.ATTR_PROTOCOLS: (1 << n.PROTO_ISO14443).to_bytes(4, "little"), n.ATTR_NFCID1: b"\x08" + os.urandom(3)}]
        if cmd == n.CMD_DEV_DOWN:
            self.stuck = False
        return (errno.EBUSY if self.stuck and cmd in (n.CMD_START_POLL, n.CMD_STOP_POLL) else 0), []


class Phone:
    def __init__(self, *a): pass
    def close(self): pass
    def transceive(self, data):
        return b"\1\x90\0" if data[1] == 0xA4 and data[5:12].hex().upper() == AID else b"\x6a\x82" if data[1] == 0xA4 else b"hi\x90\0"


class Hung:
    """The socket of a target that left mid-answer: closing it waits like the kernel does."""
    def __init__(self): self.reads = 0
    def settimeout(self, secs): pass
    def send(self, data): pass
    def recv(self, size):
        self.reads += 1
        raise socket.timeout("timed out")
    def close(self):
        signal.pause()  # until a signal: 30 s in the kernel


# Hanging up on it takes a second, not thirty, and asks for a reset.
RealTarget, real = n.Target, n.time
hung = RealTarget.__new__(RealTarget)
hung.sk = Hung()
try:
    hung.transceive(b"x")
except OSError:
    pass
start = real.monotonic()
hung.close()
assert real.monotonic() - start < 5 and hung.sk.reads == 2 and RealTarget.stuck
quick = RealTarget.__new__(RealTarget)
quick.sk, RealTarget.stuck = socket.socketpair()[0], False
quick.close()
assert not RealTarget.stuck

clock = [100.0]
Phone.stuck = False
n.Genl, n.Target = Kernel, Phone
n.time = type("T", (), {"monotonic": staticmethod(lambda: clock[0]), "clock_gettime": staticmethod(lambda c: clock[0]),
                        "CLOCK_BOOTTIME": 0, "strftime": staticmethod(lambda f: "")})
d = n.Daemon()
d.dev_idx = 0
cards = []
d.broadcast = cards.append

# A reader stuck after a resume comes back once it has been taken down and up.
assert [d.start_poll() for _ in range(3)] == [False, False, True] and d.busy == 0

# After a hang-up that got no answer, the reset comes before the next poll.
d.g.sent = []
send = d.g.request
d.g.request = lambda fam, cmd, *a, **k: d.g.sent.append(cmd) or send(fam, cmd, *a, **k)
Phone.stuck = True
assert d.start_poll() and d.g.sent == [n.CMD_DEV_DOWN, n.CMD_DEV_UP, n.CMD_START_POLL] and not Phone.stuck


def claim(finish, **more):
    c = socket.socket(socket.AF_UNIX)
    c.settimeout(5)
    c.connect(n.EXCHANGE_PATH)
    d.accept_claim()
    c.send(json.dumps({"claim": AID, **more}).encode() + b"\n")
    d.service_claims(list(d.claims))
    got = []

    def talk():
        with c, c.makefile("r") as lines:
            for line in lines:
                got.append(json.loads(line))
                c.send(b'{"apdu": "8001000000"}\n' if "open" in got[-1] else json.dumps({"done": finish}).encode() + b"\n")
    thread = threading.Thread(target=talk, daemon=True)
    thread.start()
    return got


def touch(after):
    clock[0] += after
    d.targets_found()


FULL = [{"open": "01"}, {"rsp": "68699000"}]
a = claim(True); touch(5); assert a == FULL, a
b = claim(True)
touch(0.7); touch(0.7); touch(1.0); assert b == [] and cards == []      # still the same touch
touch(2.5); assert b == FULL                                            # lifted and back
c = claim(False); touch(5); d2 = claim(True); touch(0.7); assert c == d2 == FULL  # a failed touch may go again at once
lock = claim(True, first=True); other = claim(True); touch(5); assert lock == FULL and other == []
touch(5); assert other == FULL
touch(5); assert len(cards) == 1 and cards[0]["event"] == "card"        # nobody waiting: an ordinary read
bad = socket.socket(socket.AF_UNIX); bad.connect(n.EXCHANGE_PATH); d.accept_claim(); bad.send(b"[]"); d.service_claims(list(d.claims)); assert not d.claims
print("nfc: ok")
