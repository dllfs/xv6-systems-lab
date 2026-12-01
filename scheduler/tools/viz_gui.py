import tkinter as tk
import json, os, threading, time

STATE_LIST = ["UNUSED", "USED", "RUNNABLE", "RUNNING", "SLEEPING", "ZOMBIE"]
COLORS = {
    "UNUSED":   "#e0e0e0",
    "USED":     "#ffcc80",
    "RUNNABLE": "#81c784",
    "RUNNING":  "#64b5f6",
    "SLEEPING": "#ffb74d",
    "ZOMBIE":   "#e57373",
}

STATE_FILE = "/tmp/xv6_state_dump.json"
CTRL_FILE  = "/tmp/xv6_ctrl_cmd.json"

class Visualizer:
    def __init__(self):
        self.root = tk.Tk()
        self.root.title("XV6 Process State Transition Visualizer")
        self.root.geometry("1200x520")

        self.mode = tk.StringVar(value="auto")
        self.proc_state = {}   
        for f in (STATE_FILE, CTRL_FILE):
            try:
                if os.path.exists(f):
                    os.remove(f)
                    print(f"[GUI] Cleared old file: {f}")
            except Exception as e:
                print(f"[GUI] Warning: failed to clear {f}: {e}")

        self.tick_label_text = "Ticks: 0"
        self.proc_state = {}

        header = tk.Frame(self.root, bg="#e6e6e6")
        header.pack(side=tk.TOP, fill=tk.X)
        self.tick_label = tk.Label(header, text="Ticks: 0",
                                   font=("Arial", 11, "bold"),
                                   bg="#e6e6e6")
        self.tick_label.pack(pady=6)

        self.main = tk.Frame(self.root)
        self.main.pack(fill=tk.BOTH, expand=True, padx=8, pady=6)

        self.main.grid_rowconfigure(0, weight=1)
        for c in range(6):
            self.main.grid_columnconfigure(c, weight=1, uniform="sixcols")

        self.columns = {}  
        for idx, st in enumerate(STATE_LIST):
            col = tk.Frame(self.main, bd=1, relief="groove", bg="#f7f7f7")
            col.grid(row=0, column=idx, sticky="nsew", padx=4)

            title = tk.Label(col, text=st, font=("Arial", 11, "bold"),
                             bg="#dddddd")
            title.pack(fill=tk.X)

            inner = tk.Frame(col, bg="#f7f7f7")
            inner.pack(fill=tk.BOTH, expand=True, padx=6, pady=6)
            self.columns[st] = inner

        ctrl = tk.Frame(self.root, bg="#efefef")
        ctrl.pack(side=tk.BOTTOM, fill=tk.X)
        tk.Button(ctrl, text="Pause", command=lambda: self._write_ctrl("pause")).pack(side=tk.LEFT, padx=6, pady=6)
        tk.Button(ctrl, text="Resume", command=lambda: self._write_ctrl("resume")).pack(side=tk.LEFT, padx=6, pady=6)
        tk.Button(ctrl, text="Fork", command=lambda: self._write_ctrl("fork")).pack(side=tk.LEFT, padx=6, pady=6)
        tk.Button(ctrl, text="Exit", command=lambda: self._write_ctrl("exit")).pack(side=tk.LEFT, padx=6, pady=6)
        tk.Label(ctrl, textvariable=self.mode, bg="#efefef").pack(side=tk.RIGHT, padx=10)


        threading.Thread(target=self.reader_loop, daemon=True).start()

        self.root.after(200, self.refresh_gui)


    def reader_loop(self):
        while True:
            try:
                if os.path.exists(STATE_FILE):
                    with open(STATE_FILE, "r") as f:
                        data = json.load(f)
                    ticks = data.get("time", 0)
                    self.tick_label.config(text=f"Ticks: {ticks}")
                    procs = data.get("procs", [])
                    self.proc_state = {
                        int(p["pid"]): (p["state"], p["name"], int(p.get("qlev", -1)), int(p.get("rem", -1)))
                        for p in procs
                    }
            except Exception:
                pass
            time.sleep(0.25)

    def refresh_gui(self):
        for st in STATE_LIST:
            inner = self.columns[st]
            for w in inner.winfo_children():
                w.destroy()

        for pid in sorted(self.proc_state.keys()):
            st, name, qlev, rem = self.proc_state[pid]
            if st not in self.columns:
                continue
            box = tk.Label(
                self.columns[st],
                text=f"PID: {pid}\n{name}\nQ{qlev} · {rem}t",
                bg=COLORS.get(st, "#ddd"),
                relief="ridge",
                width=22, 
                height=3,   
                anchor="w", 
                justify="left",  
                wraplength=180  
            )
            box.pack(pady=4, fill=tk.X)

        self.root.after(200, self.refresh_gui)

    def _write_ctrl(self, action):
        try:
            with open(CTRL_FILE, "w") as f:
                if isinstance(action, dict):
                    json.dump(action, f)
                else:
                    json.dump({"action": action}, f)
        except Exception:
            pass


    def to_step(self):
        self.mode.set("step")
        self._write_ctrl("pause")

    def step_once(self):
        self.mode.set("step")
        self._write_ctrl("step")

    def to_auto(self):
        self.mode.set("auto")
        self._write_ctrl("resume")

    def start(self):
        self.root.mainloop()


if __name__ == "__main__":
    Visualizer().start()
