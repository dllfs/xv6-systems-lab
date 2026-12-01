import gdb, json, os, tempfile

STATE_FILE = "/tmp/xv6_state_dump.json"   
CTRL_FILE  = "/tmp/xv6_ctrl_cmd.json"     
STATE_MAP = {
    0: "UNUSED",
    1: "USED",
    2: "SLEEPING",
    3: "RUNNABLE",
    4: "RUNNING",
    5: "ZOMBIE",
}

for f in (STATE_FILE, CTRL_FILE):
    try:
        if os.path.exists(f):
            os.remove(f)
    except Exception:
        pass

_last_ctrl_schema = None
_step_armed = False

def _safe_int(x):
    try:
        return int(x)
    except Exception:
        return 0

def _safe_str(sv):
    try:
        s = sv.string()
        return s if s else "?"
    except Exception:
        return "?"

def _dump_state():
    try:
        ticks = _safe_int(gdb.parse_and_eval("ticks"))
        arr   = gdb.parse_and_eval("proc")
        try:
            nproc = _safe_int(gdb.parse_and_eval("NPROC"))
            if nproc <= 0:
                nproc = 64
        except Exception:
            nproc = 64

        procs = []
        for i in range(nproc):
            p  = arr[i]
            st = _safe_int(p["state"])
            if st == 0:  
                continue
            info = {
                "pid":   _safe_int(p["pid"]),
                "state": STATE_MAP.get(st, "USED"),
                "name":  _safe_str(p["name"]),
                "qlev":  _safe_int(p["qlev"]),              
                "rem":   _safe_int(p["time_slice_left"]),    
            }
            procs.append(info)

        data = {"time": ticks, "procs": procs}
        tmp = tempfile.NamedTemporaryFile("w", delete=False, dir="/tmp")
        json.dump(data, tmp)
        tmp.close()
        os.replace(tmp.name, STATE_FILE)
    except gdb.error as e:
        gdb.write(f"[GDB] dump error: {e}\n")

def _read_ctrl():
    global _last_ctrl_schema
    if not os.path.exists(CTRL_FILE):
        return ("none", {})

    try:
        with open(CTRL_FILE, "r") as f:
            obj = json.load(f)
    except Exception:
        return ("none", {})

    if isinstance(obj, dict) and "action" in obj:
        _last_ctrl_schema = "action"
        act = obj.get("action", "wait")
        if act in ("pause", "resume", "fork"):
            return (act, {})
        if act == "exit":
            return ("exit", {"pid": obj.get("pid", 0)})
        return ("none", {})

    if isinstance(obj, dict) and ("mode" in obj or "command" in obj):
        _last_ctrl_schema = "modecmd"
        cmd = obj.get("command", "wait")
        if cmd in ("pause", "resume"):
            return (cmd, {})
        if cmd == "fork":
            return ("fork", {})
        if cmd == "exit":
            return ("exit", {"pid": obj.get("pid", 0)})
        return ("none", {})

    return ("none", {})

def _ack_ctrl():
    global _last_ctrl_schema
    if _last_ctrl_schema == "action":
        payload = {"action": "wait"}
    else:
        payload = {"mode": "auto", "command": "wait"}

    try:
        tmp = tempfile.NamedTemporaryFile("w", delete=False, dir="/tmp")
        json.dump(payload, tmp)
        tmp.close()
        os.replace(tmp.name, CTRL_FILE)
    except Exception:
        pass

def _do_pause():
    try:
        gdb.execute("set var scheduler_paused = 1", to_string=True)
    except gdb.error:
        pass



def _do_resume():
    try:
        gdb.execute("set var scheduler_paused = 0", to_string=True)
    except gdb.error:
        pass


def _do_fork():
    try:
        gdb.execute("set var debug_fork_pending = 1", to_string=True)
        gdb.execute("set var scheduler_paused = 0", to_string=True)
    except gdb.error as e:
        gdb.write(f"[GDB] fork setvar error: {e}\n")


def _do_exit(pid=None):
    try:
        if not pid:
            pid = _pick_exit_pid()
        if pid and pid > 0:
            gdb.execute("set var scheduler_paused = 0", to_string=True)
            gdb.execute(f"set var debug_exit_pid = {pid}", to_string=True)
        else:
            gdb.write("[GDB] exit: no suitable user process to kill.\n")
    except gdb.error as e:
        gdb.write(f"[GDB] exit setvar error: {e}\n")



class TickBP(gdb.Breakpoint):
    def __init__(self):
        super().__init__("clockintr", gdb.BP_BREAKPOINT, internal=False)
        self.silent = True

    def stop(self):
        global _step_armed

        _dump_state()

        action, payload = _read_ctrl()

        if action == "pause":
            _do_pause()
            _ack_ctrl()
            return False           

        if action == "resume":
            _do_resume()
            _ack_ctrl()
            return False        
    
        if action == "fork":
            _do_fork()
            _ack_ctrl()
            return False

        if action == "exit":
            _do_exit(payload.get("pid"))  
            _ack_ctrl()
            return False

        if _step_armed:
            _do_pause()
            _step_armed = False
            return True

        return False

def _pick_exit_pid():

    try:
        arr = gdb.parse_and_eval("proc")
        try:
            nproc = _safe_int(gdb.parse_and_eval("NPROC"))
            if nproc <= 0:
                nproc = 64
        except Exception:
            nproc = 64

        for i in range(nproc):
            p = arr[i]
            st = _safe_int(p["state"])
            pid = _safe_int(p["pid"])
            if pid > 2 and st == 4:  
                return pid

        for i in range(nproc):
            p = arr[i]
            st = _safe_int(p["state"])
            pid = _safe_int(p["pid"])
            if pid > 2 and st == 3:  
                return pid
    except Exception:
        pass
    return 0


gdb.write("[GDB] Breakpoint at clockintr. STATE:/tmp/xv6_state_dump.json  CTRL:/tmp/xv6_ctrl_cmd.json\n")
TickBP()
gdb.write("[GDB] Ready. In another terminal: target remote :26000 ; then 'c'\n")
