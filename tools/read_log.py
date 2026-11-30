#!/usr/bin/env python3
"""Gate 3: read a test log by script before anything is concluded from it.

  python3 tools/read_log.py LOG [--commit HEX]

--commit defaults to the commit Claude last pushed (HEAD). A log from any other build stops here with
WRONG BUILD. Otherwise prints the facts, each with the log line it comes from:
  build      the [build] line (commit, dirty or not)
  boot       disc, PsoV3.dol load, the [boot] line
  end        how the run ended: fatal error, host crash (with exe+offsets to symbolize), or still running
  pace       the [pace] lines (frames per second, game work, GPU)
  slow       slow stretches ([slow] stretch lines; each slow second has a full [slow] line in the log)
  timing     the [slow] lines' GP thread and render thread parts averaged (old and new line formats), the last
             [perf] draw processing parts and [deko3d] recording copies lines, the last vertex format report
  area       the game's floor / area changes ([area]), the port menu's pause ([menu], [pause])
  devices    unmodelled register accesses ([mmio]), DSP/AX, disc and card errors
  err        the .err.log beside a numbered Switch log (logs/psoplus-NNN.log): a fatal error's message
  last       the last 15 lines

Switch logs: each launch writes logs/psoplus-NNN.log (+ .err.log); psoplus.log is a copy of the newest.
"""
import argparse
import re
import subprocess
import sys


NUM = r"([\d.]+)"
# [slow] line parts; the new lines name the vertex decode's and the copies' parts, the old ones do not
SLOW_GP_NEW = re.compile(r"GP thread {0} ms/frame busy: parsing and other {0}, vertex decode {0} \[per-draw setup {0}, decoding on "
                         r"this thread {0}, waiting for the helper {0}, HUD placement {0}; draw plans per frame {0} reused, {0} made\] "
                         r"\+ helper {0}".format(NUM))
SLOW_GP_OLD = re.compile(r"GP thread {0} ms/frame busy: parsing and other {0}, vertex decode {0} \(waiting for the helper {0}\) "
                         r"\+ helper {0}".format(NUM))
SLOW_RT_NEW = re.compile(r"recording {0} \(vertex and state copies {0} \[vertices {0} ms {0} MB, indices {0} ms {0} MB, XF chunk "
                         r"images {0} ms {0} MB, register blocks and chunk tables {0} ms {0} MB, other setup {0}; {0} register "
                         r"blocks, {0} chunk tables\], draw list {0}".format(NUM))
SLOW_RT_OLD = re.compile(r"recording {0} \(vertex and state copies {0}, draw list {0}".format(NUM))


def slow_timing(lines):
    """the [slow] lines' GP and render parts, averaged; returns printable lines"""
    gp_new, gp_old, rt_new, rt_old = [], [], [], []
    for l in lines:
        if "[slow]" not in l or "ms/frame busy" not in l:
            continue
        m = SLOW_GP_NEW.search(l)
        if m:
            gp_new.append([float(x) for x in m.groups()])
        else:
            m = SLOW_GP_OLD.search(l)
            if m:
                gp_old.append([float(x) for x in m.groups()])
        m = SLOW_RT_NEW.search(l)
        if m:
            rt_new.append([float(x) for x in m.groups()])
        else:
            m = SLOW_RT_OLD.search(l)
            if m:
                rt_old.append([float(x) for x in m.groups()])

    def avg(rows):
        return [sum(c) / len(rows) for c in zip(*rows)]

    out = []
    if gp_new:
        a = avg(gp_new)
        out.append("GP (%d new-format [slow] lines, average ms/frame): busy %.1f, parsing and other %.1f, vertex decode %.1f "
                   "[per-draw setup %.2f, decoding on this thread %.2f, waiting for the helper %.2f, HUD placement %.2f; "
                   "plans per frame %.0f reused, %.0f made] + helper %.1f" % tuple([len(gp_new)] + a))
    if gp_old:
        a = avg(gp_old)
        out.append("GP (%d old-format [slow] lines, average ms/frame): busy %.1f, parsing and other %.1f, vertex decode %.1f "
                   "(waiting for the helper %.1f) + helper %.1f" % tuple([len(gp_old)] + a))
    if rt_new:
        a = avg(rt_new)
        out.append("render (%d new-format [slow] lines, average per frame): recording %.1f ms, vertex and state copies %.1f "
                   "[vertices %.2f ms %.2f MB, indices %.2f ms %.2f MB, XF chunk images %.2f ms %.2f MB, register blocks and "
                   "chunk tables %.2f ms %.2f MB, other setup %.2f; %.0f register blocks, %.0f chunk tables], draw list %.1f"
                   % tuple([len(rt_new)] + a))
    if rt_old:
        a = avg(rt_old)
        out.append("render (%d old-format [slow] lines, average per frame): recording %.1f ms, vertex and state copies %.1f, "
                   "draw list %.1f" % tuple([len(rt_old)] + a))
    return out


def last_with(lines, pat, after=0):
    """the last line matching pat (with its number) and the `after` lines that follow it"""
    hit = None
    for i, l in enumerate(lines):
        if re.search(pat, l):
            hit = i
    if hit is None:
        return []
    return [(j + 1, lines[j]) for j in range(hit, min(len(lines), hit + 1 + after))]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("--commit", default="")
    a = ap.parse_args()
    want = a.commit or subprocess.run(["git", "rev-parse", "--short=8", "HEAD"], capture_output=True, text=True).stdout.strip()
    lines = open(a.log, encoding="utf-8", errors="replace").read().splitlines()
    build = next((l for l in lines if "[build]" in l), None)
    if not build:
        print("WRONG BUILD: no [build] line in %s (an old or empty log?)" % a.log)
        sys.exit(2)
    if want[:7] not in build:
        print("WRONG BUILD: the log is from '%s', the latest push is %s" % (build.strip(), want))
        sys.exit(2)
    print("build      %s%s" % (build.strip(), "  (DIRTY: local changes)" if "dirty" in build else ""))

    def grep(pat, n=8):
        return [(i + 1, l) for i, l in enumerate(lines) if re.search(pat, l)][:n]

    for tag, pat in (("boot", r"\[(disc|load|boot)\]"), ("end", r"FATAL|fatal|\[crash\]|Assertion|panic"),
                     ("pace", r"\[pace\]"), ("slow", r"\[slow\] stretch"), ("area", r"\[area\]|\[menu\]|\[pause\]"),
                     ("devices", r"\[mmio\]|\[dsp\].*(unknown|unexpected)|\[di\].*error|\[exi\].*(error|unknown)"),
                     ("watchdog", r"\[watchdog\]|stall|hang")):
        hits = grep(pat, 12)
        if not hits:
            print("%-10s (no lines)" % tag)
        for k, (i, l) in enumerate(hits):
            print("%-10s %6d: %s" % (tag if k == 0 else "", i, l.strip()[:220]))
    timing = slow_timing(lines)
    timing += ["%6d: %s" % (i, l.strip()[:400]) for i, l in last_with(lines, r"\[perf\]\s+draw processing parts")]
    timing += ["%6d: %s" % (i, l.strip()[:400]) for i, l in last_with(lines, r"\[deko3d\]\s+recording copies")]
    timing += ["%6d: %s" % (i, l.strip()[:400]) for i, l in last_with(lines, r"vertex formats by (decode|decode and setup) time", 5)
               if "[profile-" in l]
    if not timing:
        print("%-10s (no lines)" % "timing")
    for k, l in enumerate(timing):
        print("%-10s %s" % ("timing" if k == 0 else "", l))
    if a.log.endswith(".log") and not a.log.endswith(".err.log"):
        err = a.log[:-4] + ".err.log"
        try:
            el = open(err, encoding="utf-8", errors="replace").read().splitlines()
            print("err        %s: %s" % (err, "empty" if not el else ""))
            for l in el[:10]:
                print("           " + l.strip()[:220])
        except OSError:
            pass
    crash = [l for l in lines if "exe+" in l]
    if crash:
        print("symbolize  llvm-symbolizer --obj=psoplus.exe with the image base + each exe+ offset:")
        for l in crash[:12]:
            print("           " + l.strip()[:200])
    print("last       (%d lines in all)" % len(lines))
    for l in lines[-15:]:
        print("           " + l.strip()[:220])


if __name__ == "__main__":
    main()
