# lldb: attached to the game, run until a fatal signal outside ART's own (implicit null checks), then dump it.
import lldb, os

MAIN = int(os.environ.get("RE6_MAIN", "0"), 16)
MAIN_SIZE = 0x3300000
FATAL = ("SIGSEGV", "SIGBUS", "SIGILL", "SIGFPE", "SIGABRT")

def where(target, a):
    if MAIN and MAIN <= a < MAIN + MAIN_SIZE:
        return "main+%#x" % (a - MAIN)
    sa = target.ResolveLoadAddress(a)
    m = sa.GetModule()
    if m.IsValid():
        name = m.GetFileSpec().GetFilename()
        sym = sa.GetSymbol()
        s = sym.GetName() if sym.IsValid() else "?"
        off = a - sa.GetSymbol().GetStartAddress().GetLoadAddress(target) if sym.IsValid() else 0
        return "%s`%s+%#x" % (name, s, off)
    return "%#x" % a

def benign(target, a):
    if MAIN and MAIN <= a < MAIN + MAIN_SIZE:
        return False
    m = target.ResolveLoadAddress(a).GetModule()
    if not m.IsValid():
        return True  # (JIT code: ART's)
    n = m.GetFileSpec().GetFilename() or ""
    return n == "libart.so" or n.endswith((".oat", ".odex", ".art", ".vdex"))

def run(debugger, command, result, internal_dict):
    out = open(os.environ["RE6_OUT"], "w", buffering=1)
    target = debugger.GetSelectedTarget()
    process = target.GetProcess()
    debugger.SetAsync(False)
    ci = debugger.GetCommandInterpreter()
    res = lldb.SBCommandReturnObject()
    for sig in range(process.GetUnixSignals().GetNumSignals()):
        num = process.GetUnixSignals().GetSignalAtIndex(sig)
        name = process.GetUnixSignals().GetSignalAsCString(num)
        if name in FATAL:
            process.GetUnixSignals().SetShouldStop(num, True)
            process.GetUnixSignals().SetShouldNotify(num, True)
        elif name != "SIGTRAP" and name != "SIGSTOP":
            process.GetUnixSignals().SetShouldStop(num, False)
            process.GetUnixSignals().SetShouldNotify(num, False)
        process.GetUnixSignals().SetShouldSuppress(num, False)
    if process.GetState() == lldb.eStateRunning:
        process.Stop()
    out.write("attached, %d threads, state %d\n" % (process.GetNumThreads(), process.GetState()))
    skipped = 0
    first = True
    while True:
        if not first:
            process.Continue()
        first = False
        state = process.GetState()
        if state == lldb.eStateExited:
            out.write("process exited: status %d %s\n" % (process.GetExitStatus(), process.GetExitDescription() or ""))
            break
        if state != lldb.eStateStopped:
            out.write("state %d\n" % state)
            continue
        t = None
        for th in process:
            if th.GetStopReason() == lldb.eStopReasonSignal:
                t = th
                break
        if t is None:
            continue
        signo = t.GetStopReasonDataAtIndex(0)
        name = process.GetUnixSignals().GetSignalAsCString(signo)
        pc = t.GetFrameAtIndex(0).GetPC()
        if name not in FATAL:
            continue
        if name == "SIGSEGV" and benign(target, pc):
            skipped += 1
            continue
        process.SetSelectedThread(t)
        out.write("\n=== %s in thread '%s' (tid %d), %d ART faults skipped\n" % (name, t.GetName(), t.GetThreadID(), skipped))
        for k in ("pc", "lr", "sp", "fp"):
            v = t.GetFrameAtIndex(0).FindRegister(k).GetValueAsUnsigned()
            out.write("%s %#x  %s\n" % (k, v, where(target, v)))
        out.write("stop description: %s\n" % t.GetStopDescription(200))
        for i, f in enumerate(t):
            out.write("  #%d %#x %s\n" % (i, f.GetPC(), where(target, f.GetPC())))
            if i > 40: break
        for cmd in ("register read", "disassemble -s $pc-48 -c 20", "memory read -fx -s8 -c16 $sp"):
            ci.HandleCommand(cmd, res)
            out.write("\n(lldb) %s\n%s%s" % (cmd, res.GetOutput() or "", res.GetError() or ""))
        out.write("\n--- other threads\n")
        for th in process:
            f0 = th.GetFrameAtIndex(0)
            out.write("tid %d '%s' %s\n" % (th.GetThreadID(), th.GetName(), where(target, f0.GetPC())))
        break
    out.write("done\n")
    out.close()

def __lldb_init_module(debugger, internal_dict):
    debugger.HandleCommand("command script add -f catch.run catch")
