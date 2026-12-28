# SPDX-License-Identifier: MIT
"""Drive the Restore RAMDisk shell over QEMU's local UART and check what each CPU did."""

import hashlib
import json
import os
from pathlib import Path
import re
import selectors
import shutil
import socket
import struct
import subprocess
import time

STACK_TOP, STACK_SIZE = 0x7F000, 0x4000  # pi3_layout.h
FAILURES = (
    b"panic(",
    b"EL2 SYNC",
    b"UNHANDLED",
    b"lock timeout",
    b"[SHADOW-MMU]",
    b"[PI3-SMP] unsupported",
    b"event not found",
    b"WORKER_FAILED",
    b"GUEST_SMP FAIL",
)


class Monitor:
    """QEMU's machine protocol, for reading guest memory without the guest's help."""

    def __init__(self, sock: socket.socket):
        sock.settimeout(20)
        self.file = sock.makefile("rwb")
        self.file.readline()  # greeting
        self.call("qmp_capabilities")

    def call(self, command: str, **arguments):
        self.file.write(json.dumps({"execute": command, "arguments": arguments}).encode() + b"\n")
        self.file.flush()
        while True:
            reply = json.loads(self.file.readline())
            if "error" in reply:
                raise RuntimeError(f"QEMU monitor: {reply['error']}")
            if "return" in reply:
                return reply["return"]

    def read(self, address: int, size: int, scratch: Path) -> bytes:
        self.call("pmemsave", val=address, size=size, filename=str(scratch))
        data = scratch.read_bytes()
        scratch.unlink()
        return data


def read_stats(monitor: Monitor, address: int, scratch: Path) -> dict:
    """Pi3Stats in smp.h."""
    layout = struct.Struct("<88Q")
    words = layout.unpack(monitor.read(address, layout.size, scratch))
    sample_fields = ("translation", "access_flag", "no_leaf", "mismatches",
                     "pc", "par", "guest_root", "shadow_root", "guest_pte")
    cpus = []
    for c in range(4):
        row = words[c * 8 : c * 8 + 8]
        cpus.append(dict(timers=row[0], sgi_from=list(row[1:5]), user_irqs=row[5], faults=row[6], lock_wait_ticks=row[7]))
        start = 36 + 13 * c
        sample = words[start : start + 13]
        cpus[-1]["refetch"] = dict(zip(sample_fields, sample[:9]), shadow_pte=list(sample[9:]))
    names = ("shadow_bytes", "roots_built", "evictions", "root_loads")
    return dict(cpu=cpus, **dict(zip(names, words[32:36])))


def check_stats(stats: dict, cpus: int, *, complete: bool) -> None:
    """Every CPU must have no faults and, once the workload has run, its own timer, user code and all-to-all SGIs."""
    for c, row in enumerate(stats["cpu"]):
        if row["refetch"]["mismatches"]:
            raise RuntimeError(f"guest/shadow refetch mismatch on CPU {c}")
        if row["faults"]:
            raise RuntimeError(f"EL2 counted {row['faults']} faults on CPU {c}")
        if c >= cpus and (row["timers"] or row["user_irqs"] or any(row["sgi_from"])):
            raise RuntimeError(f"CPU {c} ran but should be off")
        if complete and c < cpus:
            missing = [s for s in range(cpus) if s != c and not row["sgi_from"][s]]
            if not row["timers"] or not row["user_irqs"] or missing:
                raise RuntimeError(f"CPU {c}: timers={row['timers']} user={row['user_irqs']} no SGI from {missing}")


def stack_used(monitor: Monitor, cpus: int, scratch: Path) -> list[int]:
    """Deepest use of each EL2 stack: QEMU's RAM starts as zeros."""
    used = []
    for c in range(cpus):
        data = monitor.read(STACK_TOP - (c + 1) * STACK_SIZE, STACK_SIZE, scratch)
        used.append(len(data.lstrip(b"\0")))
    return used


def run(cmd, log, cpus, duration, boot_timeout, kernel, ramdisk, worker_count):
    cmd = [shutil.which(cmd[0]) or cmd[0], *cmd[1:]]
    report = dict(
        cpus=cpus,
        command=cmd,
        rounds=0,
        passed=False,
        qemu=subprocess.check_output([cmd[0], "--version"], text=True).splitlines()[0],
    )
    report["sha256"] = {}
    for path in {kernel, ramdisk, *log.parent.iterdir()}:
        if path.is_file():
            with path.open("rb") as f:
                report["sha256"][path.name] = hashlib.file_digest(f, "sha256").hexdigest()
    report["workers"] = worker_count
    report["round_seconds"] = []
    report["guest_seconds"] = {}
    report["memory"] = []
    stats_address = json.loads((log.parent / "el2_symbols.json").read_text())["pi3_stats"]
    scratch = log.parent / "memory.tmp"
    ours, theirs = socket.socketpair()
    cmd += ["-chardev", f"socket,id=qmp,fd={theirs.fileno()}", "-mon", "chardev=qmp,mode=control"]
    start = time.monotonic()
    with (
        ours,
        log.open("xb") as raw,
        selectors.DefaultSelector() as sel,
        subprocess.Popen(
            cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, pass_fds=[theirs.fileno()]
        ) as q,
    ):
        theirs.close()
        sel.register(q.stdout, selectors.EVENT_READ)

        def until(marker, timeout):
            end = time.monotonic() + timeout
            buf = b""
            while marker not in buf:
                if time.monotonic() >= end or not sel.select(max(0, end - time.monotonic())):
                    raise TimeoutError(f"waiting for {marker!r}")
                chunk = os.read(q.stdout.fileno(), 8192)
                if not chunk:
                    raise RuntimeError("QEMU exited")
                raw.write(chunk)
                raw.flush()
                buf = buf[-8192:] + chunk
                for name, token in (("xnu", b"Darwin Kernel Version"), ("launchd", b"hello, launchd UUID")):
                    if token in buf:
                        report.setdefault(name + "_seconds", time.monotonic() - start)
                for message in FAILURES:
                    if message in buf:
                        raise RuntimeError(f"guest error: {message.decode()}")

        def send(line, marker, timeout=120):
            """Run LINE and return what the console printed."""
            before = log.stat().st_size
            q.stdin.write(line.encode() + b"\n")
            q.stdin.flush()
            until(marker, timeout)
            with log.open("rb") as f:
                f.seek(before)
                return f.read().decode(errors="replace")

        def memory_sample():
            text = send("smp_guest memory; echo STAT$((7+5))", b"STAT12")
            found = re.search(r"GUEST_MEMORY (.*) end", text)
            if not found:
                raise RuntimeError("no memory counts")
            pages = {k: int(v) for k, v in (item.split("=") for item in found.group(1).split())}
            report["memory"].append(dict(round=report["rounds"], **pages))

        monitor = None
        try:
            monitor = Monitor(ours)
            until(b"localhost:/ root# ", boot_timeout)
            report["shell_seconds"] = time.monotonic() - start
            found = re.search(r"vm_page_bootstrap: (\d+) free pages", log.read_text(errors="replace"))
            report["bootstrap_free_pages"] = int(found.group(1)) if found else None
            report["boot_stats"] = read_stats(monitor, stats_address, scratch)
            send("set +H; PS1=; echo READY$((2+3))", b"READY5")
            output = send("sysctl hw.ncpu hw.activecpu; echo INFO$((4+5))", b"INFO9")
            for key in ("hw.ncpu", "hw.activecpu"):
                if f"{key}: {cpus}" not in output:
                    raise RuntimeError(f"guest count mismatch: {key}")
            memory_sample()
            # Each fork dirties a private allocation before its arithmetic loop.
            send(
                "alloc(){ local a; printf -v a '%262144s' x && (( ${#a} == 262144 )); }; echo MEM$((3+3))",
                b"MEM6",
            )
            send(
                "f(){ alloc || return 1; local i=0 s=0; while ((i<2000)); do ((s+=++i)); done; ((s==2001000)); }; echo DEF$((1+1))",
                b"DEF2",
            )
            workers = " ".join(f"f & p{i}=$!;" for i in range(worker_count))
            waits = " && ".join(f'wait "$p{i}"' for i in range(worker_count))
            send(f"batch(){{ {workers} {waits} && /bin/ls / >/dev/null; }}; echo FUN$((2+5))", b"FUN7")
            begin = time.monotonic()
            while True:
                idx = report["rounds"] + 1
                round_start = time.monotonic()
                send(f"batch && echo ROUND$(({idx}+1000)) || echo WORKER_'FAILED'", f"ROUND{1000 + idx}".encode())
                report["round_seconds"].append(time.monotonic() - round_start)
                text = send(
                    f"smp_guest {worker_count} 0 && echo GUEST$(({idx}+1000)) || echo WORKER_'FAILED'",
                    f"GUEST{1000 + idx}".encode(),
                )
                for name, seconds in re.findall(r"GUEST_SMP (\w+) threads=\d+ seconds=([\d.]+)", text):
                    report["guest_seconds"].setdefault(name, []).append(float(seconds))
                report["rounds"] = idx
                report["stress_seconds"] = time.monotonic() - begin
                memory_sample()
                report["stats"] = read_stats(monitor, stats_address, scratch)
                check_stats(report["stats"], cpus, complete=False)
                print(log.parent.name, idx, round(report["stress_seconds"], 2), flush=True)
                if report["stress_seconds"] >= duration:
                    break
            check_stats(report["stats"], cpus, complete=True)
            report["el2_stack_bytes"] = stack_used(monitor, cpus, scratch)
            report["passed"] = True
        except (RuntimeError, OSError, TimeoutError) as exc:
            report["error"] = str(exc)
            if monitor and q.poll() is None:
                try:
                    report["stats"] = read_stats(monitor, stats_address, scratch)
                    registers = monitor.call("human-monitor-command", **{"command-line": "info registers -a"})
                    (log.parent / "registers.txt").write_text(registers)
                except (RuntimeError, OSError, ValueError) as later:
                    report["registers_error"] = str(later)
            raise
        finally:
            q.kill()
            q.wait()
            log.with_suffix(".json").write_text(json.dumps(report, indent=2) + "\n")
