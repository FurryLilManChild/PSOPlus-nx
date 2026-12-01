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
  timing     the [slow] lines' GP thread and render thread parts averaged (every line format so far: speed test 2's
             adds the helper wakes, the copy's CPU time and the draws merged; speed test 3's the decode split between
             the GP thread, helper1 and helper0, and the audio frames a second), the CPU by thread lines averaged per
             core and thread, the last [perf] draw processing parts, decode split and [deko3d] lines, the last vertex
             format report; speed test 4's display list skip ([slow] GP section averaged, the last [perf] line)
  benchmark  the graphics benchmark's [bench] lines (recording progress, the replay's passes) and the GX survey
             ([gxstat]) written at the end of a recording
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
# [slow] line parts; the new lines name the vertex decode's and the copies' parts, the old ones do not; the v3 lines
# (speed test 2) add waking the helper (a part of the per-draw setup), the copy's time on the CPU and the draws merged
SLOW_GP_V3 = re.compile(r"GP thread {0} ms/frame busy: parsing and other {0}, vertex decode {0} \[per-draw setup {0} \(of it waking "
                        r"the helper {0} ms, {0} wakes, of it waiting for the lock {0}\), decoding on this thread {0}, waiting for "
                        r"the helper {0}, HUD placement {0}; draw plans per frame {0} reused, {0} made\] \+ helper {0}".format(NUM))
SLOW_RT_V3 = re.compile(r"recording {0} \(vertex and state copies {0} \[vertices {0} ms {0} MB, indices {0} ms {0} MB, XF chunk "
                        r"images {0} ms {0} MB, register blocks and chunk tables {0} ms \(on the CPU {0}\) {0} MB, other setup {0}; "
                        r"{0} register blocks, {0} chunk tables\], draw list {0} of it texture uploads {0}, overlay and present {0}, "
                        r"other {0}; draws {0} in, {0} to the GPU\)".format(NUM))
CPU_LINE = re.compile(r"\[slow\]\s+CPU by thread, ms/frame \({0} frames shown\): (.*)$".format(NUM))
CPU_ITEM = re.compile(r"^(.+?)(?: \((\d+)\))? ([\d.]+|n/a)$")
SLOW_GP_NEW = re.compile(r"GP thread {0} ms/frame busy: parsing and other {0}, vertex decode {0} \[per-draw setup {0}, decoding on "
                         r"this thread {0}, waiting for the helper {0}, HUD placement {0}; draw plans per frame {0} reused, {0} made\] "
                         r"\+ helper {0}".format(NUM))
SLOW_GP_OLD = re.compile(r"GP thread {0} ms/frame busy: parsing and other {0}, vertex decode {0} \(waiting for the helper {0}\) "
                         r"\+ helper {0}".format(NUM))
SLOW_RT_NEW = re.compile(r"recording {0} \(vertex and state copies {0} \[vertices {0} ms {0} MB, indices {0} ms {0} MB, XF chunk "
                         r"images {0} ms {0} MB, register blocks and chunk tables {0} ms {0} MB, other setup {0}; {0} register "
                         r"blocks, {0} chunk tables\], draw list {0}".format(NUM))
SLOW_RT_OLD = re.compile(r"recording {0} \(vertex and state copies {0}, draw list {0}".format(NUM))
# speed test 3: who decoded the vertices, helper0's longest run, and the audio frames a second
SLOW_SPLIT = re.compile(r"decode split: GP thread {0} draws {0} vertices, helper1 {0} jobs {0} vertices, helper0 {0} jobs {0} "
                        r"vertices {0} ms, helper0 longest run between yields {0} us(?:, taken over from helper0 {0}, waiting "
                        r"for helper0 to leave the pool {0} ms)?".format(NUM))
SLOW_AX = re.compile(r"\| audio {0} AX frames/s".format(NUM))
# speed test 4: the skip of display lists wholly outside the view (GP section; older lines do not have it)
SLOW_DLC = re.compile(r"display lists {0} called, {0} skipped off-screen \({0} draws, {0} vertices\), {0} boxes made".format(NUM))


def slow_timing(lines):
    """the [slow] lines' GP and render parts, averaged; returns printable lines"""
    gp_v3, rt_v3, gp_new, gp_old, rt_new, rt_old = [], [], [], [], [], []
    for l in lines:
        if "[slow]" not in l or "ms/frame busy" not in l:
            continue
        m = SLOW_GP_V3.search(l) or SLOW_GP_NEW.search(l)
        if m:
            (gp_v3 if m.re is SLOW_GP_V3 else gp_new).append([float(x) for x in m.groups()])
        else:
            m = SLOW_GP_OLD.search(l)
            if m:
                gp_old.append([float(x) for x in m.groups()])
        m = SLOW_RT_V3.search(l)
        if m:
            rt_v3.append([float(x) for x in m.groups()])
            continue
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
    split = [[float(x or 0) for x in m.groups()] for m in (SLOW_SPLIT.search(l) for l in lines if "[slow]" in l) if m]
    if split:
        a = avg(split)
        out.append("decode split (%d [slow] lines of speed test 3's format, average per frame): GP thread %.0f draws %.0f vertices, "
                   "helper1 %.0f jobs %.0f vertices, helper0 %.0f jobs %.0f vertices %.2f ms; helper0 longest run between yields "
                   "%.0f us on average, %.0f us at most; jobs taken over from helper0 %.2f, waiting for helper0 to leave the pool "
                   "%.3f ms" % tuple([len(split)] + a[:8] + [max(r[7] for r in split)] + a[8:]))
    dlc = [[float(x) for x in m.groups()] for m in (SLOW_DLC.search(l) for l in lines if "[slow]" in l) if m]
    if dlc:
        a = [sum(c) / len(dlc) for c in zip(*dlc)]
        out.append("display lists (%d [slow] lines of speed test 4's format, average per frame): %.1f called, %.1f skipped "
                   "off-screen (%.1f draws, %.0f vertices), %.2f boxes made" % tuple([len(dlc)] + a))
    ax = [float(m.group(1)) for m in (SLOW_AX.search(l) for l in lines if "[slow]" in l) if m]
    if ax:
        out.append("audio (%d [slow] lines): %.0f AX frames/s on average, lowest %.0f (200 needed)" % (len(ax), sum(ax) / len(ax), min(ax)))
    if gp_v3:
        a = avg(gp_v3)
        out.append("GP (%d [slow] lines of speed test 2's format, average ms/frame): busy %.1f, parsing and other %.1f, vertex "
                   "decode %.1f [per-draw setup %.2f (of it waking the helper %.3f, %.1f wakes, of it waiting for the lock %.3f), "
                   "decoding on this thread %.2f, waiting for the helper %.2f, HUD placement %.2f; plans per frame %.0f reused, "
                   "%.0f made] + helper %.1f" % tuple([len(gp_v3)] + a))
    if rt_v3:
        a = avg(rt_v3)
        out.append("render (%d [slow] lines of speed test 2's format, average per frame): recording %.1f ms, vertex and state "
                   "copies %.1f [vertices %.2f ms %.2f MB, indices %.2f ms %.2f MB, XF chunk images %.2f ms %.2f MB, register "
                   "blocks and chunk tables %.2f ms (on the CPU %.2f) %.2f MB, other setup %.2f; %.0f register blocks, %.0f chunk "
                   "tables], draw list %.1f (texture uploads %.1f), overlay and present %.1f, other %.1f; draws %.0f in, %.0f to "
                   "the GPU" % tuple([len(rt_v3)] + a))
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


def cpu_by_thread(lines):
    """the [slow] CPU by thread lines: each core's threads, ms/frame averaged over the lines that have them"""
    acc, order, nlines = {}, [], 0
    for l in lines:
        m = CPU_LINE.search(l)
        if not m:
            continue
        nlines += 1
        for core_part in m.group(2).split("; "):
            cm = re.match(r"core (\d+) (.*)$", core_part)
            if not cm:
                continue
            for item in cm.group(2).split(", "):
                im = CPU_ITEM.match(item)
                if not im:
                    continue
                key = (int(cm.group(1)), im.group(1) + (" (%s)" % im.group(2) if im.group(2) else ""))
                if key not in acc:
                    acc[key] = []
                    order.append(key)
                if im.group(3) != "n/a":
                    acc[key].append(float(im.group(3)))
    if not nlines:
        return []
    parts = []
    for core in sorted({k[0] for k in order}):
        items = ["%s %s" % (k[1], "%.1f" % (sum(acc[k]) / len(acc[k])) if acc[k] else "n/a") for k in order if k[0] == core]
        parts.append("core %d %s" % (core, ", ".join(items)))
    return ["CPU by thread (%d [slow] lines, average ms/frame): %s" % (nlines, "; ".join(parts))]


def benchmark(lines):
    """the graphics benchmark: every [bench] line (recording, the replay's passes) and the [gxstat] survey that follows a
    recording's end; the passes' fps and GP / render / GPU ms side by side"""
    out, survey = [], False
    for i, l in enumerate(lines):
        if "[bench]" in l:
            out.append("%6d: %s" % (i + 1, l.strip()[:600]))
            survey = "GX survey" in l
        elif survey and "[gxstat]" in l:
            out.append("%6d: %s" % (i + 1, l.strip()[:300]))
        elif survey and l.strip():
            survey = False
    passes = [m for m in (BENCH_PASS.search(l) for l in lines) if m]
    for m in passes:
        r = BENCH_RT.search(m.string)
        rt = ("render thread %s ms (recording %s, register blocks %s, on the CPU %s, draw list %s, waiting for the GPU %s), GPU %s ms"
              % r.groups()) if r else "render thread n/a"
        d = BENCH_DLC.search(m.string)
        dl = ("; display lists %s called, %s skipped (%s draws, %s vertices), %s boxes made" % d.groups()) if d else ""
        out.append("pass %s, copy method %s%s: %s fps; GP thread %s ms/frame; %s%s" % (
            m.group(1), m.group(2), ", " + m.group(3) if m.group(3) else "", m.group(4), m.group(5), rt, dl))
    return out or ["(no lines)"]


# speed test 3: "pass 2 (copy method 0): ..."; speed test 4 names the pass's other settings and adds the display list skip
BENCH_PASS = re.compile(r"\[bench\] pass (\d+) \(copy method (\d+)(?:, ([^)]*))?\): fps {0} .*?; GP thread {0} ms/frame".format(NUM))
BENCH_DLC = re.compile(r"display lists {0} called, {0} skipped off-screen \({0} draws, {0} vertices\), {0} boxes made".format(NUM))
BENCH_RT = re.compile(r"render thread {0} ms \(recording {0}: .*?register blocks and chunk tables {0} \(on the CPU {0}\); "
                      r"draw list {0}; waiting for the GPU {0}\), GPU {0} ms".format(NUM))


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
    timing = slow_timing(lines) + cpu_by_thread(lines)
    timing += ["%6d: %s" % (i, l.strip()[:400]) for i, l in last_with(lines, r"\[perf\]\s+draw processing parts")]
    timing += ["%6d: %s" % (i, l.strip()[:400]) for i, l in last_with(lines, r"\[perf\]\s+vertex decode split")]
    timing += ["%6d: %s" % (i, l.strip()[:400]) for i, l in last_with(lines, r"\[perf\]\s+display lists per frame")]
    timing += ["%6d: %s" % (i, l.strip()[:400]) for i, l in last_with(lines, r"\[deko3d\] .*draws per frame")]
    timing += ["%6d: %s" % (i, l.strip()[:400]) for i, l in last_with(lines, r"\[deko3d\]\s+recording copies")]
    timing += ["%6d: %s" % (i, l.strip()[:400]) for i, l in last_with(lines, r"vertex formats by (decode|decode and setup) time", 5)
               if "[profile-" in l]
    if not timing:
        print("%-10s (no lines)" % "timing")
    for k, l in enumerate(timing):
        print("%-10s %s" % ("timing" if k == 0 else "", l))
    for k, l in enumerate(benchmark(lines)):
        print("%-10s %s" % ("benchmark" if k == 0 else "", l))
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
