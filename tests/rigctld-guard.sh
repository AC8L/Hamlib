#!/bin/sh
# System test for the guard in rigctld (tests/rigctld_guard.c): the options
# --guard, --refuse-modes and --max-tx, on the dummy radio. No sound hardware
# and no radio are needed.
#
# Part of "make check". rigctld is taken from the current directory, which is
# the build tree's tests/, unless RIGCTLD names it. Case names as arguments
# run only those cases.

RIGCTLD=${RIGCTLD:-./rigctld}
export RIGCTLD

if [ ! -x "$RIGCTLD" ]; then
    echo "FAIL: rigctld not found in the current directory"
    exit 1
fi

if ! command -v python3 >/dev/null 2>&1; then
    echo "SKIP: python3 (the client of this test) not found"
    exit 77
fi

tmp_dir=$(mktemp -d "${TMPDIR:-/tmp}/rigctld-guard.XXXXXX") || exit 1
trap 'rm -rf "$tmp_dir"' 0
trap 'exit 1' 1 2 3 15

cat >"$tmp_dir/cases.py" <<'PY'
import os
import re
import signal
import socket
import struct
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor

RIGCTLD = os.environ["RIGCTLD"]
TMP = sys.argv[1]
SLOW = 20           # bound of every wait for something that must happen
REFUSED = "RPRT -9"
OK = "RPRT 0"

PORTS = []
PORT_LOCK = threading.Lock()


# Whatever started this test may ignore them, and rigctld would inherit that
signal.signal(signal.SIGHUP, signal.SIG_DFL)
signal.signal(signal.SIGQUIT, signal.SIG_DFL)


class Failed(Exception):
    pass


def check(condition, message):
    if not condition:
        raise Failed(message)


def equal(got, wanted, what):
    check(got == wanted, "%s: %r, not %r" % (what, got, wanted))


def reserve_ports(count):
    # All at once, so that no two servers of this test get the same port
    socks = [socket.socket() for _ in range(count)]
    for s in socks:
        s.bind(("127.0.0.1", 0))
        PORTS.append(s.getsockname()[1])
    for s in socks:
        s.close()


def new_port():
    with PORT_LOCK:
        return PORTS.pop()


def until(what, test, bound=SLOW):
    end = time.monotonic() + bound
    while True:
        if test():
            return
        check(time.monotonic() < end, "%s: not within %s s" % (what, bound))
        time.sleep(0.05)


class Client:
    def __init__(self, port):
        self.sock = socket.create_connection(("127.0.0.1", port), SLOW)
        self.sock.settimeout(SLOW)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.file = self.sock.makefile("rb")

    def send(self, data):
        self.sock.sendall(data if isinstance(data, bytes) else data.encode())

    def line(self):
        data = self.file.readline()
        check(data, "the server closed the connection")
        return data.decode().rstrip("\n")

    def ask(self, command, lines=1):
        """Send a command and return its reply's lines (one: as a string)."""
        self.send(command + "\n")
        reply = [self.line() for _ in range(lines)]
        return reply[0] if lines == 1 else reply

    def ext(self, command):
        """Send a command in extended form; its lines up to RPRT."""
        self.send(command + "\n")
        return self.rest()

    def rest(self):
        reply = [self.line()]
        while not re.search(r"RPRT -?\d+$", reply[-1]):
            reply.append(self.line())
        return reply

    def ptt(self):
        return self.ask("t")

    def close(self):
        self.file.close()
        self.sock.close()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()


class Server:
    number = 0

    def __init__(self, *options, model=("-m", "1")):
        with PORT_LOCK:
            Server.number += 1
            self.log_name = os.path.join(TMP, "log%d" % Server.number)
        self.port = new_port()
        self.log_file = open(self.log_name, "wb")
        self.process = subprocess.Popen(
            [RIGCTLD, *model, "-T", "127.0.0.1", "-t", str(self.port),
             "-vvvvv", *options],
            stdin=subprocess.DEVNULL, stdout=self.log_file,
            stderr=self.log_file)
        try:
            until("start of rigctld " + " ".join(options), self.answers)
        except BaseException:
            self.__exit__()     # "with" does not call it for a constructor
            raise

    def answers(self):
        check(self.process.poll() is None, "rigctld ended:\n" + self.log()[-2000:])
        try:
            with Client(self.port) as client:
                client.ask("f")
            return True
        except OSError:
            return False

    def client(self):
        return Client(self.port)

    def log(self):
        with open(self.log_name, errors="replace") as log:
            return log.read()

    def end(self, signum=signal.SIGTERM):
        """TERM, as systemd ends it; the log up to the end."""
        self.process.send_signal(signum)
        equal(self.process.wait(SLOW), 0, "exit status after %s" % signum)
        return self.log()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        if self.process.poll() is None:
            self.process.kill()
        self.process.wait()
        self.log_file.close()


class TxStream:
    """A transmit stream, and the frames that key the radio through it."""

    def __init__(self, client, options=""):
        reply = client.ext("+\\stream_open AUDIO_TX PCM_S16 48000 channels=1"
                           + options)
        equal(reply[-1], OK, "stream_open")
        values = dict(line.split(": ", 1) for line in reply if ": " in line)
        self.id = int(values["stream_id"])
        self.token = int(values["subscribe_token"])
        self.udp_port = int(values["udp_port"])
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)

    def ptt(self, ptt):
        payload = struct.pack(">IBBdd", 1 << 1, 0, ptt, 0.0, 0.0)
        header = struct.pack(">BBHIIQIBBHHH", 1, 1, self.id, self.token, 0, 0,
                             48000, 0, 1, 0, 0x40, len(payload))
        self.sock.sendto(header + payload, ("127.0.0.1", self.udp_port))

    def key(self, observer):
        # Sent again until it is seen: a datagram may be lost
        def keyed():
            self.ptt(1)
            return observer.ptt() == "1"
        until("keying by the stream's metadata", keyed)


def stays_keyed(client, seconds):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        equal(client.ptt(), "1", "PTT")
        time.sleep(0.2)


def guard_refuses_modes():
    with Server("--refuse-modes=CW,CWR") as server, server.client() as c:
        for command in ("M CW 0", "M cw 0", "M CWR 0", "M CW-R 0", "M cwr 0",
                        'M "CW" 0', "M  CW  500", "M 2 0", "M 0x2 0",
                        "M None 0", "M nonsense 0", "M CW,USB 0",
                        "X CW 0", "X cw 0", "X CWR 0",
                        "K 7074000 CW 0", "K 7074000 cw 0", "K 7074000 CWR 0",
                        'K 7074000 "CW" 0',
                        "\\set_mode CW 0", "\\set_split_mode CW 0",
                        "\\set_split_freq_mode 7074000 CW 0"):
            equal(c.ask(command), REFUSED, command)

        for command, sep in (("+M CW 0", "\n"), (";M CW 0", ";"),
                             ("|M CW 0", "|"), (",\\set_mode CW 0", ","),
                             ("+\\set_mode CW 0", "\n")):
            reply = "\n".join(c.ext(command))
            check(reply.endswith(REFUSED), "%s: %r" % (command, reply))

        # A command that comes in pieces, and two in one packet
        for piece in ("M", " ", "C", "W", " 0", "\n"):
            c.send(piece)
            time.sleep(0.02)
        equal(c.line(), REFUSED, "a split M CW 0")
        equal(c.ask("M USB 0\nM CW 0", 2), [OK, REFUSED], "two commands")

        equal(c.ask("m", 2)[0], "USB", "mode")
        equal(c.ask("X LSB 0"), OK, "X LSB 0")
        equal(c.ask("K 7074000 USB 0"), OK, "K 7074000 USB 0")
        equal(c.ask("x", 2)[0], "USB", "split mode")
        check("CW" in c.ask("M ?", 2)[0], "M ? does not list the modes")

        # The argument moves with a VFO in front of it
        equal(c.ask("\\set_vfo_opt 1"), OK, "set_vfo_opt")
        equal(c.ask("M VFOA CW 0"), REFUSED, "M VFOA CW 0")
        equal(c.ask("K VFOA 7074000 CW 0"), REFUSED, "K VFOA 7074000 CW 0")
        equal(c.ask("M VFOA USB 0"), OK, "M VFOA USB 0")
        equal(c.ask("\\set_vfo_opt 0"), OK, "set_vfo_opt")

        # Only the modes: nothing else is refused without --guard
        equal(c.ask("E 1"), OK, "E 1 without --guard")

        # A refusal is no fault of the radio: it is not opened again
        log = server.log()
        check("i/o error" not in log, "rigctld reopened the radio")
        check(re.search(r"guard.*set_mode", log), "no refusal in the log")

    with Server() as server, server.client() as c:
        equal(c.ask("M CW 0"), OK, "M CW 0 without the option")
        equal(c.ask("m", 2)[0], "CW", "mode without the option")


def command_table():
    text = subprocess.run([RIGCTLD, "--help"], stdout=subprocess.PIPE,
                          check=True).stdout.decode(errors="replace")
    text = text[text.index("Commands (some"):]
    names = re.findall(r"(?:^|\s)\S: (\w+) *\(", text)
    check(len(names) > 100, "only %d commands in --help" % len(names))
    return names


def class_table():
    text = subprocess.run([RIGCTLD, "--guard-list"], stdout=subprocess.PIPE,
                          check=True).stdout.decode()
    return dict(line.split() for line in text.splitlines())


def guard_classes_every_command():
    names = command_table()
    classes = class_table()
    equal(sorted(set(names) - set(classes)), [], "commands without a class")
    equal(sorted(set(classes) - set(names)), [], "classes without a command")
    equal(sorted(set(classes.values())), ["mode-checked", "passed", "refused"],
          "the classes")
    equal(sorted(n for n in classes if classes[n] == "mode-checked"),
          ["set_mode", "set_split_freq_mode", "set_split_mode"],
          "mode-checked commands")

    with Server("--guard") as server:
        # By its long name every refused command is refused
        for name in sorted(n for n in classes if classes[n] == "refused"):
            with server.client() as c:
                equal(c.ask("\\%s 1 1 1" % name), REFUSED, name)

        with server.client() as c:
            for command in ("w FA;", "W FA; 0", "E 1", "G UP", "B 1", "g VFO 0",
                            "b TEST", "\\set_conf rts_state ON",
                            "\\send_raw ; FA;", "\\halt", "V MEM", "S 1 MEM"):
                equal(c.ask(command), REFUSED, command)

            # The rest of a refused line is not taken for commands
            before = c.ask("f")
            equal(c.ask("H 1 F 1234567 0"), REFUSED, "H 1")
            equal(c.ask("f"), before, "frequency after H")

            # The byte that is the command's number in the table
            c.send(b"\xa4 ; FA;\n")
            equal(c.line(), REFUSED, "send_raw by its number")

            equal(c.ask("F 7074000"), OK, "F 7074000")
            equal(c.ask("f"), "7074000", "f")
            equal(c.ask("t"), "0", "t")
            equal(c.ask("T 0"), OK, "T 0")
            equal(c.ask("V VFOA"), OK, "V VFOA")
            equal(c.ask("M CW 0"), OK, "M CW 0 without --refuse-modes")

            c.send("\\dump_state\n")
            equal(c.line(), "1", "dump_state's protocol")
            equal(c.line(), "1", "dump_state's model")

        with server.client() as c:
            reply = c.ext("+\\stream_caps")
            equal(reply[-1], OK, "stream_caps")
            check(any("AUDIO_RX" in line for line in reply), "no AUDIO_RX")

        with server.client() as c:
            equal(c.ask("\\set_vfo_opt 1"), OK, "set_vfo_opt")
            equal(c.ask("F MEM 7074000"), REFUSED, "F MEM 7074000")
            equal(c.ask("F VFOA 7074000"), OK, "F VFOA 7074000")

        check("i/o error" not in server.log(), "rigctld reopened the radio")


def guard_unkeys_on_disconnect():
    with Server("--guard") as server, server.client() as b:
        with server.client() as a:
            equal(a.ask("T 1"), OK, "T 1")
            equal(b.ptt(), "1", "PTT")
        until("PTT off after the disconnect", lambda: b.ptt() == "0", 3)

        # Released by the client itself, then keyed by another: left alone
        with server.client() as a:
            equal(a.ask("T 1"), OK, "T 1")
            equal(a.ask("T 0"), OK, "T 0")
            equal(b.ask("T 1"), OK, "T 1 of the other")
        stays_keyed(b, 1)

    with Server() as server, server.client() as b:
        with server.client() as a:
            equal(a.ask("T 1"), OK, "T 1")
        stays_keyed(b, 2)


def guard_keeps_other_clients_keying():
    with Server("--guard") as server, server.client() as a:
        equal(a.ask("T 1"), OK, "T 1")
        with server.client() as b:
            equal(b.ptt(), "1", "PTT")
        stays_keyed(a, 1.5)


def guard_max_tx_unkeys():
    with Server("--max-tx=2") as server, server.client() as a:
        equal(a.ask("T 1"), OK, "T 1")
        start = time.monotonic()
        until("PTT off at the limit", lambda: a.ptt() == "0", 4)
        took = time.monotonic() - start
        check(took > 1.5, "unkeyed after %.1f s" % took)

        # A new transmission has the whole limit again
        for _ in range(3):
            equal(a.ask("T 1"), OK, "T 1")
            time.sleep(1)
            equal(a.ptt(), "1", "PTT of a short transmission")
            equal(a.ask("T 0"), OK, "T 0")

        # Asking again does not make one longer
        start = time.monotonic()
        while a.ptt() == "1" or time.monotonic() - start < 0.1:
            check(time.monotonic() - start < 4, "T 1 again kept the radio keyed")
            if time.monotonic() - start < 1.5:
                equal(a.ask("T 1"), OK, "T 1")
            time.sleep(0.1)


def guard_max_tx_none():
    with Server("--max-tx=0") as server, server.client() as a:
        equal(a.ask("T 1"), OK, "T 1")
        stays_keyed(a, 4)


def guard_unkeys_streams():
    # Without a limit, so that it is the end of the client that unkeys
    with Server("--guard") as server, server.client() as b:
        # Keyed by a stream's metadata: at the end of its client ...
        with server.client() as a:
            TxStream(a).key(b)
        until("PTT off after the stream's client", lambda: b.ptt() == "0", 3)

        # ... also when the stream was closed before the client went
        with server.client() as a:
            stream = TxStream(a)
            stream.key(b)
            equal(a.ext("+\\stream_close %d" % stream.id)[-1], OK,
                  "stream_close")
        until("PTT off after a closed stream", lambda: b.ptt() == "0", 3)

    with Server("--max-tx=2") as server, server.client() as a:
        TxStream(a).key(a)
        until("PTT off at the limit", lambda: a.ptt() == "0", 6)


def guard_unkeys_a_silent_stream():
    with Server("--guard") as server, server.client() as a:
        TxStream(a, " keepalive_timeout=5").key(a)
        # The connection stays open and asks; only the stream is silent
        start = time.monotonic()
        until("PTT off after the stream's silence", lambda: a.ptt() == "0", 10)
        check(time.monotonic() - start > 3, "unkeyed before the silence")


def guard_unkeys_at_end():
    for option, signum in (("--guard", signal.SIGTERM),
                           ("--max-tx=600", signal.SIGTERM),
                           ("--guard", signal.SIGHUP),
                           ("--guard", signal.SIGQUIT)):
        with Server(option) as server, server.client() as a:
            equal(a.ask("T 1"), OK, "T 1")
            keyed_log = len(server.log())
            log = server.end(signum)[keyed_log:]
            off = log.find("dummy_set_ptt entered")
            close = log.find("dummy_close entered")
            check(0 <= off < close,
                  "%s, %s: PTT off at %d, close at %d of the log's end"
                  % (option, signum, off, close))

    with Server() as server, server.client() as a:
        equal(a.ask("T 1"), OK, "T 1")
        keyed_log = len(server.log())
        check("dummy_set_ptt entered" not in server.end()[keyed_log:],
              "PTT set off without the options")


class Proxy:
    """In front of a second rigctld: a radio that does not always obey."""

    def __init__(self, port):
        self.radio_port = port
        self.failures = 0       # answer so many "T ... 0" with this error
        self.error = b"RPRT -8\n"
        self.key_error = None   # the radio keys, but this is its answer
        self.seen = 0
        self.no_ptt = False     # answer every T with RPRT -11
        self.down = False       # the link to the radio is gone
        self.links = []
        self.replace = None     # what goes back in place of the next reply
        self.listener = socket.socket()
        self.listener.bind(("127.0.0.1", 0))
        self.listener.listen(5)
        self.port = self.listener.getsockname()[1]
        threading.Thread(target=self.serve, daemon=True).start()

    def serve(self):
        while True:
            client, _ = self.listener.accept()
            if self.down:
                client.close()
                continue
            self.links.append(client)
            radio = socket.create_connection(("127.0.0.1", self.radio_port))
            threading.Thread(target=self.commands, args=(client, radio),
                             daemon=True).start()
            threading.Thread(target=self.replies, args=(radio, client),
                             daemon=True).start()

    def cut(self):
        self.down = True
        for link in self.links:
            try:
                link.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
        self.links = []

    def commands(self, client, radio):
        try:
            for line in client.makefile("rb"):
                if re.match(rb"T.* 0$", line.strip()):
                    self.seen += 1
                if self.no_ptt and line.startswith(b"T"):
                    client.sendall(b"RPRT -11\n")
                    continue
                if re.match(rb"T.* 0$", line.strip()):
                    if self.failures:
                        self.failures -= 1
                        client.sendall(self.error)
                        continue
                elif self.key_error and re.match(rb"T.* 1$", line.strip()):
                    self.replace, self.key_error = self.key_error, None
                radio.sendall(line)
            radio.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass

    def replies(self, radio, client):
        try:
            while True:
                data = radio.recv(4096)
                if not data:
                    break
                if self.replace:
                    data, self.replace = self.replace, None
                client.sendall(data)
            client.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass


def guard_tries_again():
    with Server() as radio, radio.client() as r:
        proxy = Proxy(radio.port)
        model = ("-m", "2", "-r", "127.0.0.1:%d" % proxy.port)
        with Server("--guard", model=model) as server:
            with server.client() as a:
                equal(a.ask("T 1"), OK, "T 1")
                equal(r.ptt(), "1", "the radio's PTT")
                proxy.failures = 3
            until("PTT off at the fourth try", lambda: r.ptt() == "0", 10)
            check(proxy.seen >= 4, "%d tries" % proxy.seen)

            # A client whose own T 0 fails
            with server.client() as a:
                equal(a.ask("T 1"), OK, "T 1")
                proxy.failures = 2
                a.send("T 0\n")
                until("PTT off after a failed T 0", lambda: r.ptt() == "0", 15)


def guard_trusts_no_soft_error():
    with Server() as radio, radio.client() as r:
        proxy = Proxy(radio.port)
        model = ("-m", "2", "-r", "127.0.0.1:%d" % proxy.port)
        with Server("--guard", model=model) as server:
            # "Not available" to the unkey: the radio is still keyed
            with server.client() as a:
                equal(a.ask("T 1"), OK, "T 1")
                proxy.error = b"RPRT -11\n"
                proxy.failures = 2
            until("PTT off after two RPRT -11", lambda: r.ptt() == "0", 10)
            equal(proxy.seen, 3, "tries")

            # "Rejected" to a keying that did key
            with server.client() as a:
                proxy.key_error = b"RPRT -9\n"
                equal(a.ask("T 1"), REFUSED, "T 1")
                until("PTT off after a rejected T 1",
                      lambda: proxy.seen > 3 and r.ptt() == "0", 5)

    # A radio without a PTT: the guard does not try for ever
    with Server() as radio:
        proxy = Proxy(radio.port)
        proxy.no_ptt = True
        model = ("-m", "2", "-r", "127.0.0.1:%d" % proxy.port)
        with Server("--guard", model=model) as server:
            with server.client() as a:
                equal(a.ask("T 1"), "RPRT -11", "T 1 without a PTT")
                until("the one try", lambda: proxy.seen > 0, 5)
                time.sleep(2.5)
                equal(proxy.seen, 1, "tries without a PTT")


def guard_trusts_no_repeated_metadata():
    with Server() as radio, radio.client() as r:
        proxy = Proxy(radio.port)
        model = ("-m", "2", "-r", "127.0.0.1:%d" % proxy.port)
        with Server("--guard", model=model) as server, server.client() as a:
            stream = TxStream(a)

            def released():
                stream.ptt(0)
                return proxy.seen > 0
            until("the first PTT off by metadata", released)
            time.sleep(0.5)     # its answer is there, and no unkey is owed

            # Rejected, though it keyed the radio, and so are the first unkeys
            seen = proxy.seen
            proxy.error = b"RPRT -9\n"
            proxy.failures = 2
            proxy.key_error = b"RPRT -9\n"

            # Once: a second one would succeed, and make the next "off" new
            stream.ptt(1)
            until("the keying by metadata", lambda: proxy.key_error is None)

            # The same "off" as before: nothing of it reaches the radio
            def unkeyed():
                stream.ptt(0)
                return proxy.seen >= seen + 3 and r.ptt() == "0"
            until("PTT off while the stream repeats its off", unkeyed, 10)


def guard_forgets_errors_after_a_release():
    with Server() as radio, radio.client() as r:
        proxy = Proxy(radio.port)
        model = ("-m", "2", "-r", "127.0.0.1:%d" % proxy.port)
        with Server("--guard", "--max-tx=2", model=model) as server:
            with server.client() as b:
                with server.client() as a:
                    equal(a.ask("T 1"), OK, "T 1")
                    proxy.error = b"RPRT -6\n"
                    proxy.failures = 2
                until("two failed unkeys", lambda: proxy.failures == 0, 5)
                equal(b.ask("T 0"), OK, "T 0 by another client")
                equal(b.ask("T 1"), OK, "T 1 by another client")
                until("PTT off at the limit", lambda: r.ptt() == "0", 6)
                check("opening the rig again" not in server.log(),
                      "the guard reopened a healthy rig")


def lose_link(option, unkeys):
    with Server() as radio, radio.client() as r:
        proxy = Proxy(radio.port)
        model = ("-m", "2", "-r", "127.0.0.1:%d" % proxy.port)
        with Server(option, model=model) as server:
            with server.client() as a:
                equal(a.ask("T 1"), OK, "T 1")
                proxy.cut()
                equal(r.ptt(), "1", "the radio's PTT without its link")
                proxy.down = False
                # No command after the loss: nothing tells rigctld of it
                unkeys(server, a, lambda: r.ptt() == "0")
            equal(r.ptt(), "0", "PTT")


def guard_unkeys_after_an_unseen_loss():
    def leaves(_, a, off):
        a.close()
        until("PTT off after the client went", off)

    def limit(_, a, off):
        until("PTT off at the limit", off)

    def end(server, _, off):
        server.end()
        check(off(), "rigctld ended and left the radio keyed")

    lose_link("--guard", leaves)
    lose_link("--max-tx=1", limit)
    lose_link("--guard", end)


def guard_unkeys_after_a_lost_link():
    with Server() as radio, radio.client() as r:
        proxy = Proxy(radio.port)
        model = ("-m", "2", "-r", "127.0.0.1:%d" % proxy.port)
        with Server("--guard", model=model) as server:
            with server.client() as a:
                equal(a.ask("T 1"), OK, "T 1")
                proxy.cut()
                # rigctld gives up on the radio, and with it on the client
                a.send("F 7074000\n")
                a.file.read()
            equal(r.ptt(), "1", "the radio's PTT without its link")

            # The link is back and no client asks for anything
            proxy.down = False
            until("PTT off with the link back", lambda: r.ptt() == "0")


def guard_reads_a_failed_stream_open():
    opening = "+\\stream_open audio_tx pcm_s16 48000 channels=1"

    # Without "+" the command is refused before its options are read
    with Server("--guard") as server, server.client() as c:
        equal(c.ask(opening[1:]), "RPRT -8", "stream_open without +")
        equal(c.ext("+T 0"), ["set_ptt: 0", OK], "T 0 after it")

    with Server("-A", "secret") as server, server.client() as c:
        for command, name in ((opening, "stream_open:"), ("+T 0", "set_ptt: 0")):
            reply = c.ext(command)
            check(reply[0].startswith(name) and len(reply) == 2,
                  "%s without the password: %r" % (command, reply))

    with Server() as radio:
        proxy = Proxy(radio.port)
        model = ("-m", "2", "-r", "127.0.0.1:%d" % proxy.port)
        with Server("--guard", model=model) as server:
            # The link goes, and rigctld gives up: the rig is closed
            with server.client() as a:
                proxy.cut()
                a.send("F 7074000\n")
                a.file.read()

            with server.client() as c:
                equal(c.ext(opening)[-1], "RPRT -6", "stream_open, rig closed")
                proxy.down = False
                equal(c.ext("+T 0"), ["set_ptt: 0", OK], "T 0 after it")


def guard_checks_its_options():
    for option in ("--max-tx=x", "--max-tx=", "--max-tx=-1", "--max-tx=3601",
                   "--max-tx=5s", "--max-tx=99999999999999999999",
                   "--refuse-modes=NOSUCH", "--refuse-modes=CW,NOSUCH",
                   "--refuse-modes=", "--refuse-modes=CW,,CWR",
                   "--refuse-modes=None"):
        run = subprocess.run([RIGCTLD, "-m", "1", "-t", "1", "-T", "256.0.0.1",
                              option], stdout=subprocess.PIPE,
                             stderr=subprocess.PIPE, timeout=SLOW)
        equal(run.returncode, 2, option)
        check(run.stderr, option + ": no message")

    text = subprocess.run([RIGCTLD, "--help"], stdout=subprocess.PIPE,
                          check=True).stdout.decode(errors="replace")
    for option in ("--guard", "--refuse-modes=", "--max-tx="):
        check(option in text, option + " is not in --help")


CASES = [guard_checks_its_options, guard_refuses_modes,
         guard_classes_every_command, guard_unkeys_on_disconnect,
         guard_keeps_other_clients_keying, guard_max_tx_unkeys,
         guard_max_tx_none, guard_unkeys_streams, guard_unkeys_a_silent_stream,
         guard_unkeys_at_end, guard_tries_again,
         guard_trusts_no_soft_error, guard_trusts_no_repeated_metadata,
         guard_forgets_errors_after_a_release, guard_unkeys_after_an_unseen_loss,
         guard_unkeys_after_a_lost_link, guard_reads_a_failed_stream_open]


def run(case):
    try:
        case()
        return None
    except Failed as reason:
        return str(reason)
    except Exception as error:
        return "%s: %s" % (type(error).__name__, error)


cases = [c for c in CASES if not sys.argv[2:] or c.__name__ in sys.argv[2:]]
reserve_ports(50)

with ThreadPoolExecutor(4) as pool:
    results = list(pool.map(run, cases))

for case, reason in zip(cases, results):
    print("ok: " + case.__name__ if reason is None
          else "FAIL (%s): %s" % (case.__name__, reason))

sys.stdout.flush()
# Not sys.exit(): the proxy's threads may still wait
os._exit(1 if any(results) or not cases else 0)
PY

python3 "$tmp_dir/cases.py" "$tmp_dir" "$@" || exit 1
echo "All rigctld guard tests passed."
