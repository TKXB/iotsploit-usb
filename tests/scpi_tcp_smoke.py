#!/usr/bin/env python3
"""Protocol smoke suite for the iotsploit-usb SCPI/TCP daemon.

Transport-level coverage the C unit tests cannot reach: real sockets, real
response framing, real reconnects. The same checks run against any daemon
build, which is how the Windows port is validated from a Linux box.

    # spawn a daemon on a free port and test it (this is what ctest runs)
    scpi_tcp_smoke.py --daemon build/examples/daemon/usbscpi_daemon

    # or point it at an already-running daemon, local or remote
    scpi_tcp_smoke.py 127.0.0.1 5025
"""
import os, socket, subprocess, sys, tempfile, time, zlib

proc = None
if sys.argv[1] == "--daemon":
    # Let the OS pick a free port, then hand it to the daemon. Racy in
    # principle; in a test run nothing else is competing for it.
    probe = socket.socket()
    probe.bind(("127.0.0.1", 0))
    HOST, PORT = "127.0.0.1", probe.getsockname()[1]
    probe.close()
    proc = subprocess.Popen([sys.argv[2], HOST, str(PORT)],
                            stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
    deadline = time.time() + 10
    while time.time() < deadline:                 # wait for the listener
        try:
            socket.create_connection((HOST, PORT), timeout=0.5).close()
            break
        except OSError:
            if proc.poll() is not None:
                sys.exit(f"daemon exited early with {proc.returncode}")
            time.sleep(0.1)
    else:
        proc.kill(); sys.exit("daemon never started listening")
else:
    HOST, PORT = sys.argv[1], int(sys.argv[2])

fails, passes = [], 0

def check(name, cond, detail=""):
    global passes
    if cond:
        passes += 1
        print(f"  PASS  {name}")
    else:
        fails.append(name)
        print(f"  FAIL  {name}  {detail}")

class Dev:
    def __init__(self, host, port):
        self.s = socket.create_connection((host, port), timeout=5)
        self.buf = b""
    def close(self): self.s.close()
    def _fill(self):
        d = self.s.recv(65536)
        if not d: raise EOFError("peer closed")
        self.buf += d
    def write(self, cmd):
        self.s.sendall(cmd.encode() + b"\n")
    def write_data_write(self, payload):
        len_str = str(len(payload)).encode("ascii")
        hdr = b"DATA:WRITE #" + str(len(len_str)).encode("ascii") + len_str
        self.s.sendall(hdr + payload)
    def read_msg(self):
        # Framing per the protocol: '#' -> definite-length block, else to '\n'.
        while not self.buf: self._fill()
        if self.buf[0:1] == b"#":
            while len(self.buf) < 2: self._fill()
            n = int(self.buf[1:2])
            while len(self.buf) < 2 + n: self._fill()
            ln = int(self.buf[2:2+n])
            head = 2 + n
            while len(self.buf) < head + ln: self._fill()
            payload = self.buf[head:head+ln]
            self.buf = self.buf[head+ln:]
            while not self.buf.startswith(b"\n"):
                if not self.buf: self._fill()
                else: break
            if self.buf.startswith(b"\n"): self.buf = self.buf[1:]
            return payload
        while b"\n" not in self.buf: self._fill()
        line, _, rest = self.buf.partition(b"\n")
        self.buf = rest
        return line
    def query(self, cmd):
        self.write(cmd)
        return self.read_msg()
    def query_multiline(self, cmd):
        """HELP:HEADers? writes one line per pattern and ends with a blank
        line (see host/rust/src/session.rs::query_multiline)."""
        self.write(cmd)
        out = []
        for _ in range(4096):
            line = self.read_msg()
            if line == b"":
                return b"\n".join(out)
            out.append(line)
        raise RuntimeError("multi-line response did not terminate")

print(f"== connecting to {HOST}:{PORT} ==")
d = Dev(HOST, PORT)

check("*IDN?", d.query("*IDN?") == b"IoTSploit,tcp-demo,0001,0.1.0",
      repr(d.buf))

d.write("GPIO 2,1")               # non-query: must send nothing back
check("GPIO? after set", d.query("GPIO? 2") == b"1")
d.write("GPIO 2,0")
check("GPIO? after clear", d.query("GPIO? 2") == b"0")

err = d.query("SYSTem:ERRor?")
check("no errors queued", err.startswith(b"0,"), err)

# multi-command line: the batch fix means a failure must not eat the rest
d.write("GPIO 3,1;GPIO 4,1")
check("batched commands both applied",
      d.query("GPIO? 3") == b"1" and d.query("GPIO? 4") == b"1")

# names from before the command standard still work, undescribed
d.write("GPIO:SET 5,1")
check("old GPIO:SET/GPIO:GET? aliases", d.query("GPIO:GET? 5") == b"1")

# error path
d.write("NO:SUCH:COMMAND")
err = d.query("SYSTem:ERRor?")
check("bad command queues an error", err.startswith(b"-1"), err)
d.write("*CLS")

def wait_state(want, timeout=10):
    deadline = time.time() + timeout
    state = b""
    while time.time() < deadline:
        state = d.query("DEMO:SCAN:STATe?")
        if state == want: break
        time.sleep(0.2)
    return state

# job: STARt -> STATe? RUNNING ... DONE -> COUNt? -> FETCh?
check("job starts IDLE", d.query("DEMO:SCAN:STATe?") == b"IDLE")
d.write("DEMO:SCAN:STARt")
check("job is RUNNING", d.query("DEMO:SCAN:STATe?") == b"RUNNING")
state = wait_state(b"DONE")
check("job reaches DONE", state == b"DONE", state)
cnt = d.query("DEMO:SCAN:COUNt?")
check("job count == 8", cnt == b"8", cnt)
row0 = d.query("DEMO:SCAN:FETCh? 0")
check("job row 0 shape", row0.startswith(b'"demo-ap-0"') and row0.count(b",") == 4, row0)
rows_ok = all(d.query(f"DEMO:SCAN:FETCh? {i}").startswith(f'"demo-ap-{i}"'.encode())
              for i in range(int(cnt)))
check("all job rows fetch", rows_ok)
d.write("DEMO:SCAN:CLEar")
check("CLEar forgets results", d.query("DEMO:SCAN:COUNt?") == b"0" and
      d.query("DEMO:SCAN:STATe?") == b"IDLE")

# the old trigger/done/fetch names drive the same job
d.write("DEMO:SCAN")
deadline = time.time() + 10
done = b"0"
while time.time() < deadline:
    done = d.query("DEMO:SCAN:DONE?")
    if done == b"1": break
    time.sleep(0.2)
check("old DEMO:SCAN/DONE? aliases", done == b"1", done)
check("old DEMO:SCAN? alias", d.query("DEMO:SCAN? 1").startswith(b'"demo-ap-1"'))

# definite-length binary block -- the path most likely to expose a send() bug
for size in (16, 512, 4096):
    blk = d.query(f"DEMO:DATA? {size}")
    check(f"block read {size}B length", len(blk) == size, f"got {len(blk)}")
    check(f"block read {size}B payload", blk == bytes(i & 0xFF for i in range(size)))

# descriptor discovery
hdrs = d.query_multiline("SYSTem:HELP:HEADers?")
check("HELP:HEADers? lists commands",
      b"DEMO:SCAN:STARt" in hdrs and b"DEMO:DATA?" in hdrs
      and b"SYSTem:EXEC?" in hdrs and b"FILE:OPEN" in hdrs,
      hdrs[:120])
desc = d.query("SYSTem:HELP:DESCription?")
check("descriptor has DEV record", b"DEV" in desc and b"max_block=65536" in desc, desc[:80])
check("descriptor has CMD records", desc.count(b"CMD ") == 24, f"got {desc.count(b'CMD ')}")
check("descriptor has EXEC and FILE CMDs",
      b"CMD SYSTem:EXEC?" in desc and b"CMD SYSTem:EXEC:STARt" in desc
      and b"CMD FILE:OPEN" in desc and b"CMD FILE:CRC32?" in desc)
check("aliases are not described", b"CMD GPIO:SET" not in desc and b"CMD DEMO:SCAN?" not in desc)
check("descriptor has WF record", b"WF demo-scan" in desc and b"done=DEMO:SCAN:STATe?:DONE" in desc)
check("descriptor params", b"param=pin:u32:req param=value:bool:req" in desc)

# shell command execution (SYSTem:EXEC*)
check("EXEC starts IDLE", d.query("SYSTem:EXEC:STATe?") == b"IDLE")
sync_out = d.query('SYSTem:EXEC? "echo sync-ok"')
check("SYSTem:EXEC? output", sync_out.strip() == b"sync-ok", repr(sync_out))
check("SYSTem:EXEC:CODE? after sync", d.query("SYSTem:EXEC:CODE?") == b"0")

if proc is not None and os.name != "nt":
    ml = d.query('SYSTem:EXEC? "printf \'line1\\nline2\\n\'; printf \'err1\\n\' >&2"')
    check("SYSTem:EXEC? multiline+stderr", ml == b"line1\nline2\nerr1\n", repr(ml))

d.write('SYSTem:EXEC:STARt "echo async-done"')
deadline = time.time() + 5
exec_state = b"RUNNING"
while time.time() < deadline:
    exec_state = d.query("SYSTem:EXEC:STATe?")
    if exec_state != b"RUNNING":
        break
    time.sleep(0.02)
check("async EXEC reaches DONE", exec_state == b"DONE", exec_state)
check("async EXEC code == 0", d.query("SYSTem:EXEC:CODE?") == b"0")
async_out = d.query("SYSTem:EXEC:OUTPut?")
check("async EXEC output", async_out.strip() == b"async-done", repr(async_out))
d.write("SYSTem:EXEC:CLEar")
check("EXEC CLEar resets IDLE", d.query("SYSTem:EXEC:STATe?") == b"IDLE")

# async EXEC failure + single error latch
d.write('SYSTem:EXEC:STARt "exit 7"')
deadline = time.time() + 5
exec_state = b"RUNNING"
while time.time() < deadline:
    exec_state = d.query("SYSTem:EXEC:STATe?")
    if exec_state != b"RUNNING":
        break
    time.sleep(0.02)
check("failed EXEC reaches FAILED", exec_state == b"FAILED", exec_state)
check("failed EXEC code == 7", d.query("SYSTem:EXEC:CODE?") == b"7")
err = d.query("SYSTem:ERRor?")
check("failed EXEC queues one SCPI error", err.startswith(b"-200,"), err)
check("second STATe? does not re-queue error",
      d.query("SYSTem:EXEC:STATe?") == b"FAILED" and d.query("SYSTem:ERRor?").startswith(b"0,"))
d.write("SYSTem:EXEC:CLEar")
check("failed EXEC CLEar resets IDLE", d.query("SYSTem:EXEC:STATe?") == b"IDLE")

if proc is not None and os.name != "nt":
    d.write('SYSTem:EXEC:STARt "sleep 10"')
    check("long EXEC is RUNNING", d.query("SYSTem:EXEC:STATe?") == b"RUNNING")
    d.write("SYSTem:EXEC:STOP")
    check("EXEC STOP transitions to DONE", d.query("SYSTem:EXEC:STATe?") == b"DONE")
    d.write("SYSTem:EXEC:CLEar")
    check("stopped EXEC CLEar resets IDLE", d.query("SYSTem:EXEC:STATe?") == b"IDLE")

# binary file transfer (FILE:* + DATA:WRITE / DATA:READ?)
if proc is not None:
    tmp_fd, tmp_path = tempfile.mkstemp(prefix="usbscpi_daemon_xfer_")
    os.close(tmp_fd)
    try:
        chunk_64k = bytes((i * 31 + 7) & 0xFF for i in range(65536))
        chunk_mid = bytes(range(256)) * 4 + b"\x00\r\n#99999binary-mid\x00"
        chunk_tail = b"\x00append-tail\r\n#12\xff"
        full_payload = chunk_64k + chunk_mid + chunk_tail
        expected_crc = zlib.crc32(full_payload) & 0xFFFFFFFF

        check("FILE starts IDLE", d.query("FILE:STATe?") == b"IDLE")
        d.write(f'FILE:OPEN "{tmp_path}",WRITE')
        check("FILE state WRITE", d.query("FILE:STATe?") == b"WRITE")
        check("DATA:FREE? == 65536", d.query("DATA:FREE?") == b"65536")

        # Upload a full 64 KiB chunk + binary chunk with NUL/CR/LF/#
        d.write_data_write(chunk_64k)
        d.write_data_write(chunk_mid)
        d.write("FILE:CLOSe")
        check("FILE state IDLE after close", d.query("FILE:STATe?") == b"IDLE")

        # Append trailing chunk
        d.write(f'FILE:OPEN "{tmp_path}",APPEND')
        check("FILE state APPEND", d.query("FILE:STATe?") == b"APPEND")
        d.write_data_write(chunk_tail)
        d.write("FILE:CLOSe")
        check("FILE state IDLE after append close", d.query("FILE:STATe?") == b"IDLE")

        check("FILE:SIZE? by path",
              int(d.query(f'FILE:SIZE? "{tmp_path}"')) == len(full_payload))
        check("FILE:CRC32? matches",
              int(d.query(f'FILE:CRC32? "{tmp_path}"')) == expected_crc)

        # Read back via DATA:READ?, FILE:SEEK, and FILE:READ?
        d.write(f'FILE:OPEN "{tmp_path}",READ')
        check("FILE state READ", d.query("FILE:STATe?") == b"READ")
        check("FILE:SIZE? open handle", int(d.query("FILE:SIZE?")) == len(full_payload))
        check("DATA:COUNt? initial", int(d.query("DATA:COUNt?")) == len(full_payload))

        first_data_read = d.query("DATA:READ? 2048")
        check("DATA:READ? 2048 matches prefix",
              first_data_read == full_payload[:2048], f"len={len(first_data_read)}")

        seek_off = len(chunk_64k) + 123
        d.write(f"FILE:SEEK {seek_off}")
        mid_read = d.query("DATA:READ? 64")
        check("FILE:SEEK + DATA:READ? matches slice",
              mid_read == full_payload[seek_off:seek_off + 64])

        d.write("FILE:SEEK 0")
        downloaded = bytearray()
        while int(d.query("DATA:COUNt?")) > 0:
            part = d.query("FILE:READ? 4000")
            if not part:
                break
            downloaded.extend(part)
        d.write("FILE:CLOSe")
        check("full FILE:READ? download matches", bytes(downloaded) == full_payload,
              f"got {len(downloaded)} expected {len(full_payload)}")

        d.write(f'FILE:DELete "{tmp_path}"')
        err = d.query("SYSTem:ERRor?")
        check("FILE:DELete succeeds without SCPI error", err.startswith(b"0,"), err)
        check("FILE:DELete unlinked file", not os.path.exists(tmp_path))
    finally:
        if os.path.exists(tmp_path):
            os.unlink(tmp_path)

# reconnect: usbscpi_clear() must leave the next session clean
d.write("DEMO:DATA? 4096")   # leave a reply unread, then drop the link
d.close()
time.sleep(0.3)
d2 = Dev(HOST, PORT)
check("reconnect works", d2.query("*IDN?") == b"IoTSploit,tcp-demo,0001,0.1.0")
check("state clean after reconnect", d2.query("SYSTem:ERRor?").startswith(b"0,"))
d2.close()

if proc:
    proc.kill(); proc.wait()

print(f"\n{passes} passed, {len(fails)} failed")
if fails:
    print("FAILED:", ", ".join(fails)); sys.exit(1)
print("ALL PASS")
