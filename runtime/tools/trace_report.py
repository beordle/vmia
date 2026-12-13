"""Summarize retained VMIA kernel events and optionally annotate guest PCs."""
import argparse
import bisect
from collections import Counter, defaultdict
import json
from pathlib import Path
import re
import struct
import subprocess


class Elf:
    """Little-endian ELF64 symbols. The caller supplies the image's relocation bias."""
    def __init__(self, path, bias):
        self.name, self.bias = path.name, bias
        data = path.read_bytes()
        if data[:6] != b"\x7fELF\x02\x01":
            raise ValueError(f"{path} requires a little-endian ELF64 file")
        shoff, = struct.unpack_from("<Q", data, 40)
        size, count = struct.unpack_from("<HH", data, 58)
        if count and (size < 64 or shoff + count * size > len(data)):
            raise ValueError(f"invalid section table in {path}")
        sections = [struct.unpack_from("<IIQQQQIIQQ", data, shoff + i * size) for i in range(count)]
        symbols = {}
        for _, kind, _, _, start, length, link, _, _, step in sections:
            if kind not in (2, 11) or step < 24 or link >= count:
                continue
            base, n = sections[link][4:6]
            if base + n > len(data) or start + length > len(data) or length % step:
                raise ValueError(f"invalid symbol table in {path}")
            for pos in range(start, start + length, step):
                off, info, _, section, addr, span = struct.unpack_from("<IBBHQQ", data, pos)
                if not section or not span or off >= n or info & 15 not in (2, 10):
                    continue
                end = data.find(b"\0", base + off, base + n)
                if end > base + off and span > symbols.get(addr, (0,))[0]:
                    symbols[addr] = (span, data[base + off:end].decode(errors="replace"))
        self.symbols = symbols
        self.addresses = sorted(symbols)

    def lookup(self, pc):
        offset = pc - self.bias
        index = bisect.bisect_right(self.addresses, offset) - 1
        if index >= 0:
            addr = self.addresses[index]
            size, name = self.symbols[addr]
            if offset < addr + size:
                return f"{self.name}!{name}+{offset - addr:#x}"
        return None


def android_frames(text):
    """Only join by the process and Linux sysTid, never by the Java tid."""
    result = defaultdict(list)
    pid = tid = None
    for line in text.splitlines():
        if line.startswith("-----"):
            match = re.match(r"----- pid (\d+) ", line)
            pid, tid = (int(match[1]) if match else None), None
        elif line.startswith('"'):
            tid = None
        elif pid and (match := re.search(r"\bsysTid=(\d+)\b", line)):
            tid = int(match[1])
        elif tid and line.strip().startswith(("at ", "native: #", "- waiting", "- locked")):
            frames = result[pid, tid]
            if len(frames) < 12:
                frames.append(line.strip())
    return result


def summarize(history, snapshot, pid=None, tid=None, images=(), frames=None):
    meta = history["metadata"]
    if snapshot["metadata"]["session"] != meta["session"]:
        raise ValueError("timeline and waits come from different sessions")

    def selected(e):
        return (pid is None or e["pid"] == pid) and (tid is None or e["tid"] == tid)

    def brief(e):
        row = {k: e[k] for k in ("source", "seq", "pid", "tid", "identity", "process", "comm",
                                  "time_ns", "event", "call", "syscall", "pc", "tx")}
        if e["pc"]:
            for process, image in images:
                if process == e["process"] and (name := image.lookup(e["pc"])):
                    row["symbol"] = name
                    break
        return row

    metrics = defaultdict(list)
    maxima, counts, errors, exits, limits = {}, Counter(), Counter(), Counter(), {}
    starts, deliveries, hv = {}, {}, {}
    incomplete = Counter()
    mapping, scheduling = Counter(), Counter()
    vma = {}
    sources, ready, workers = {}, {}, {}
    longest = None
    interrupts = Counter()
    interrupted = {}
    producer_counts = Counter()

    def latency(name, begin, end):
        if not begin or end["time_ns"] < begin["time_ns"]:
            if selected(end):
                incomplete[name] += 1
            return
        if not (selected(begin) or selected(end)):
            return
        duration = end["time_ns"] - begin["time_ns"]
        metrics[name].append(duration)
        if name not in maxima or duration > maxima[name]["ns"]:
            maxima[name] = dict(ns=duration, begin=brief(begin), end=brief(end))

    for e in history["events"]:
        kind, tx, identity = e["event"], e["tx"], e["identity"]
        if selected(e):
            counts[kind] += 1
            if kind == "resource.limit":
                pool = limits.setdefault(e["resource"], dict(count=0, last=None))
                pool.update(count=pool["count"] + 1, last=e)
            if kind == "binder.fail" and e["result"] < 0:
                errors[str(e["result"])] += 1
            if kind == "memory.vma":
                op = vma.setdefault(e["op"], Counter())
                for field in ("calls", "probes", "conflicts", "acquire_ns", "recomputed", "rebuilds", "region_bytes", "index_bytes"):
                    if field in e:
                        op[field] += e[field]
                for field in ("peak_regions", "peak_slots"):
                    if field in e:
                        op[field] = max(op[field], e[field])
            if kind == "memory.map":
                for field in ("map_calls", "map_bytes", "map_ns", "batches", "failures"):
                    mapping[field] += e[field]
            if kind == "sched.wake":
                sources[identity] = e
            elif kind in ("sched.ready", "sched.yield"):
                source = sources.pop(identity, None)
                # Wake source and ready are written together. Refuse a stale
                # source even when an older ring interval has been overwritten.
                if source and (source["time_ns"], source["call"], source["wait"]) != (
                        e["time_ns"], e["call"], e["wait"]):
                    source = None
                ready[identity] = e, source
            elif kind == "sched.run":
                old = workers.get(identity)
                workers[identity] = e["worker"]
                start, source = ready.pop(identity, (None, None))
                if start and start["time_ns"] + e["duration_ns"] == e["time_ns"]:
                    scheduling["matched"] += 1
                    if old is not None and old != e["worker"]:
                        scheduling["migrations"] += 1
                    if source:
                        scheduling["with_producer"] += 1
                        producer_counts[source["waker_identity"], identity] += 1
                    if not longest or e["duration_ns"] > longest["queue_ns"]:
                        longest = dict(queue_ns=e["duration_ns"], worker=e["worker"], previous_worker=old,
                                       reason=start["reason"] if start["event"] == "sched.ready" else "yield",
                                       blocked_ns=start["duration_ns"], ready=brief(start), run=brief(e),
                                       producer=dict(identity=source["waker_identity"], pid=source["peer_pid"],
                                                     tid=source["peer_tid"], publish_to_ready_ns=source["duration_ns"])
                                       if source else None)
                else:
                    scheduling["initial_or_unmatched"] += 1
            if kind == "sched.execution":
                for field in ("engine_wall_ns", "engine_cpu_ns", "runtime_cpu_ns"):
                    if e[field] is None:
                        incomplete[field] += 1
                        continue
                    label = "sched." + field[:-3]
                    metrics[label].append(e[field])
                    if label not in maxima or e[field] > maxima[label]["ns"]:
                        maxima[label] = dict(ns=e[field], end=brief(e))
            if kind == "sched.slice":
                if e["outcome"] in ("service", "quantum", "kick") and e["pc"] and not e["call"]:
                    key = e["process"], e["pc"]
                    interrupts[key] += 1
                    interrupted[key] = e
                for field in ("cpu_ns", "off_cpu_ns", "queue_ns", "sync_ns"):
                    label = "sched." + field[:-3]
                    metrics[label].append(e[field])
                    if label not in maxima or e[field] > maxima[label]["ns"]:
                        maxima[label] = dict(ns=e[field], end=brief(e))
            if kind == "hv.exit":
                exits[str(e["result"])] += 1
            if kind in ("sys.return", "sched.ready", "sched.run") and e["duration_ns"]:
                label = {"sys.return": "syscall." + e["syscall"], "sched.ready": "sched.blocked",
                         "sched.run": "sched.runnable"}[kind]
                metrics[label].append(e["duration_ns"])
                if label not in maxima or e["duration_ns"] > maxima[label]["ns"]:
                    maxima[label] = dict(ns=e["duration_ns"], end=brief(e))
        if kind == "hv.enter":
            hv[identity] = e
        elif kind == "hv.exit":
            start = hv.pop(identity, None)
            # These events are adjacent in this task's shard on an uninterrupted slice.
            if start and (start["source"] != e["source"] or start["seq"] + 1 != e["seq"]):
                start = None
            latency("hv.slice", start, e)
        elif tx and kind in ("binder.queue", "binder.reply", "mach.send"):
            starts[kind.split(".")[0], tx] = e
            if kind == "binder.reply" and e["parent"]:
                delivery = deliveries.pop(e["parent"], None)
                latency("binder.service", delivery, e)
        elif tx and kind in ("binder.deliver", "mach.receive"):
            family = kind.split(".")[0]
            start = starts.pop((family, tx), None)
            label = "binder.reply_queue" if family == "binder" and e["flags"] & 2 else family + ".queue"
            latency(label, start, e)
            if family == "binder" and not e["flags"] & 3:
                deliveries[tx] = e

    stats = {}
    for label, samples in metrics.items():
        samples.sort()
        count = len(samples)
        stats[label] = dict(count=count, total_ns=sum(samples), p50_ns=samples[(count - 1) // 2],
                            p95_ns=samples[(95 * count - 1) // 100], slowest=maxima[label])
    waits = []
    for e in snapshot["events"]:
        if not selected(e):
            continue
        row = dict(e, **brief(e))
        if frames and (stack := frames.get((e["pid"], e["tid"]))):
            row["anr_frames"] = stack
        waits.append(row)
    return dict(metadata=meta, wait_metadata=snapshot["metadata"], counts=counts, limits=limits,
                mapping=mapping, vma=vma, scheduling=scheduling, longest_queue=longest,
                interrupted_pcs=[dict(samples=n, example=brief(interrupted[key]))
                                 for key, n in interrupts.most_common(20)],
                wake_edges=[dict(producer=a, target=b, count=n)
                            for (a, b), n in producer_counts.most_common(20)],
                binder_errors=errors, hv_exit_reasons=exits, missing_starts=incomplete, latency=stats,
                waits=waits)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("vmia")
    p.add_argument("recording", type=Path)
    p.add_argument("--pid", type=int)
    p.add_argument("--tid", type=int)
    p.add_argument("--chain", type=int, help="follow current wait edges for this TID")
    p.add_argument("--waits-json", type=Path, help="use a saved trace waits --json sample from this session")
    p.add_argument("--anr", type=Path, help="contemporaneous Android thread dump")
    p.add_argument("--elf", action="append", default=[], metavar="PROCESS:BIAS:PATH",
                   help="process identity from the recording, relocation bias, local ELF64 file")
    args = p.parse_args()
    if args.chain and (args.pid or args.tid or args.waits_json):
        p.error("use --chain without --pid, --tid or --waits-json")

    def query(kind, *opts):
        return json.loads(subprocess.check_output([args.vmia, "trace", kind, args.recording, "--json", *opts]))

    try:
        images = []
        for spec in args.elf:
            process, base, path = spec.split(":", 2)
            images.append((int(process), Elf(Path(path), int(base, 0))))
        frames = android_frames(args.anr.read_text(errors="replace")) if args.anr else {}
        if args.waits_json:
            waiting = json.loads(args.waits_json.read_text())
        else:
            waiting = query("waits", *(["--chain", str(args.chain)] if args.chain else []))
        history = query("timeline")
        print(json.dumps(summarize(history, waiting, args.pid, args.tid, images, frames), indent=2))
    except (subprocess.CalledProcessError, ValueError, KeyError, TypeError, OSError, struct.error) as error:
        p.error(str(error))


if __name__ == "__main__":
    main()
