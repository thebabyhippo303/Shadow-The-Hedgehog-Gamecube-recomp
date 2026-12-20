# SPDX-License-Identifier: GPL-3.0-only
"""The launcher window with Tk, for systems without GTK (Windows): the same picker, buttons and settings as the GTK
window in launcher.py, which supplies everything that is not drawing (settings, status, the renderer's files)."""
import os
import queue
import socket
import subprocess
import sys
import threading
import time
import tkinter as tk
from pathlib import Path
from tkinter import filedialog, messagebox, ttk

BG, CARD, TEXT, SUB, ACCENT, GOOD, BAD = "#11141b", "#1a1f2b", "#e8ecf4", "#8a90a0", "#f5a623", "#5fd38d", "#ff6b6b"


def main(L):
    """L: the launcher module (its settings, status and renderer-settings functions)."""

    root = tk.Tk()
    root.title("Shadow the Hedgehog")
    root.configure(bg=BG)
    root.minsize(860, 560)
    style = ttk.Style(root)
    style.theme_use("clam")
    style.configure(".", background=BG, foreground=TEXT, fieldbackground=CARD)
    style.configure("Card.TFrame", background=CARD)
    style.configure("Card.TLabel", background=CARD, foreground=TEXT)
    style.configure("Sub.TLabel", background=CARD, foreground=SUB)
    style.configure("Note.TLabel", background=BG, foreground=SUB)
    style.configure("Title.TLabel", background=CARD, foreground=TEXT, font=("Segoe UI", 15, "bold"))
    style.configure("Play.TButton", background=ACCENT, foreground="#1a1205", font=("Segoe UI", 15, "bold"), padding=(22, 10))
    style.map("Play.TButton", background=[("disabled", "#4a4f5c"), ("active", "#ffb83d")])
    style.configure("Ghost.TButton", background=CARD, foreground=TEXT, padding=(10, 5))
    style.map("Ghost.TButton", background=[("active", "#252b3a"), ("disabled", CARD)], foreground=[("disabled", SUB)])
    style.configure("Card.TCheckbutton", background=CARD, foreground=TEXT)
    style.configure("TCombobox", fieldbackground=CARD, background=CARD, foreground=TEXT, arrowcolor=TEXT)
    style.map("TCombobox", fieldbackground=[("readonly", CARD)], foreground=[("readonly", TEXT)])
    root.option_add("*TCombobox*Listbox.background", CARD)
    root.option_add("*TCombobox*Listbox.foreground", TEXT)

    settings = L.load_settings()
    state = {"proc": None, "log": None, "lan": None, "stopped": False}

    def save():
        L.save_settings(settings)

    # --- header: title, game picker, the play buttons
    head = ttk.Frame(root, style="Card.TFrame", padding=16)
    head.pack(fill="x", padx=14, pady=(14, 8))
    titles = ttk.Frame(head, style="Card.TFrame")
    titles.pack(side="left", fill="x", expand=True)
    ttk.Label(titles, text="Shadow the Hedgehog", style="Title.TLabel").pack(anchor="w")
    ttk.Label(titles, text="GameCube · native port · Eye of Providence renderer", style="Sub.TLabel").pack(anchor="w")
    picker = ttk.Frame(titles, style="Card.TFrame")
    picker.pack(anchor="w", pady=(8, 0))
    game_var = tk.StringVar(value=settings["game"])
    game_btns = []
    for gid in L.GAME_IDS:
        b = tk.Radiobutton(picker, text=L.SHORT[gid], value=gid, variable=game_var, indicatoron=0, command=lambda: on_game(),
                           bg=CARD, fg=TEXT, selectcolor=ACCENT, activebackground="#252b3a", activeforeground=TEXT,
                           relief="solid", bd=1, padx=12, pady=4, font=("Segoe UI", 10))
        b.pack(side="left", padx=(0, 6))
        game_btns.append(b)
    plays = ttk.Frame(head, style="Card.TFrame")
    plays.pack(side="right")
    play_btn = ttk.Button(plays, text="▶  PLAY", style="Play.TButton", command=lambda: on_play())
    play_btn.pack(fill="x")
    local2_btn = ttk.Button(plays, text="LOCAL 2 PLAYERS", style="Ghost.TButton", command=lambda: on_play(local2=True))
    local2_btn.pack(fill="x", pady=(6, 0))
    lan_row = ttk.Frame(plays, style="Card.TFrame")
    lan_row.pack(fill="x", pady=(6, 0))
    lan_host_btn = ttk.Button(lan_row, text="HOST ON LAN", style="Ghost.TButton", command=lambda: on_lan_host())
    lan_host_btn.pack(side="left", fill="x", expand=True)
    lan_join_btn = ttk.Button(lan_row, text="JOIN ON LAN", style="Ghost.TButton", command=lambda: on_play(lan="join"))
    lan_join_btn.pack(side="left", fill="x", expand=True, padx=(6, 0))

    body = ttk.Frame(root)
    body.pack(fill="both", expand=True, padx=14)
    # --- setup card
    setup = ttk.Frame(body, style="Card.TFrame", padding=16)
    setup.pack(side="left", fill="both", expand=True, padx=(0, 7))
    ttk.Label(setup, text="SETUP", style="Sub.TLabel").pack(anchor="w")
    grid = ttk.Frame(setup, style="Card.TFrame")
    grid.pack(fill="x", pady=8)
    rows = {}
    for i, (key, name) in enumerate((("disc", "Disc"), ("renderer", "Renderer"), ("host", "Host"), ("game", "Game"))):
        ttk.Label(grid, text=name, style="Card.TLabel").grid(row=i, column=0, sticky="nw", padx=(0, 12), pady=2)
        v = tk.Label(grid, text="", bg=CARD, fg=TEXT, justify="left", anchor="w", wraplength=300)
        v.grid(row=i, column=1, sticky="w", pady=2)
        rows[key] = v
    btns = ttk.Frame(setup, style="Card.TFrame")
    btns.pack(anchor="w", pady=4)
    ttk.Button(btns, text="Choose disc…", style="Ghost.TButton", command=lambda: on_choose()).pack(side="left")
    setup_btn = ttk.Button(btns, text="Set up…", style="Ghost.TButton", command=lambda: on_setup())
    setup_btn.pack(side="left", padx=(8, 0))
    more = ttk.Frame(setup, style="Card.TFrame")
    more.pack(side="bottom", anchor="w")
    for label, cb in (("Controls", lambda: on_controls()), ("Saves folder", lambda: on_saves()), ("About", lambda: on_about())):
        ttk.Button(more, text=label, style="Ghost.TButton", command=cb).pack(side="left", padx=(0, 8))

    # --- settings card
    card = ttk.Frame(body, style="Card.TFrame", padding=16)
    card.pack(side="left", fill="both", expand=True, padx=(7, 0))
    ttk.Label(card, text="SETTINGS", style="Sub.TLabel").pack(anchor="w")
    r = ttk.Frame(card, style="Card.TFrame")
    r.pack(fill="x", pady=(8, 4))
    ttk.Label(r, text="Internal resolution", style="Card.TLabel").pack(side="left")
    scale_names = [t for _, t in L.SCALES]
    scale = ttk.Combobox(r, values=scale_names, state="readonly", width=22)
    scale.set(next((t for k, t in L.SCALES if k == settings.get("scale", 2)), scale_names[1]))
    scale.pack(side="right")

    def on_scale(_e):
        settings["scale"] = next(k for k, t in L.SCALES if t == scale.get())
        save()
    scale.bind("<<ComboboxSelected>>", on_scale)

    pm_row = ttk.Frame(card, style="Card.TFrame")
    pm_row.pack(fill="x", pady=(2, 4))
    ttk.Label(pm_row, text="Controller menu", style="Card.TLabel").pack(side="left")
    pm_items = list(L.PAD_MENUS)
    cur_pm = str(settings.get("pad_menu") or "guide")
    if cur_pm not in {k for k, _ in pm_items}:
        pm_items.append((cur_pm, f"Custom ({cur_pm})"))
    pad_menu = ttk.Combobox(pm_row, values=[t for _, t in pm_items], state="readonly", width=22)
    pad_menu.set(next((t for k, t in pm_items if k == cur_pm), pm_items[0][1]))
    pad_menu.pack(side="right")

    def on_pad_menu(_e):
        settings["pad_menu"] = next(k for k, t in pm_items if t == pad_menu.get())
        save()
    pad_menu.bind("<<ComboboxSelected>>", on_pad_menu)
    for key, text in (("fullscreen", "Full screen"), ("vsync", "Vertical sync"), ("overlay", "Performance overlay (F3)")):
        var = tk.BooleanVar(value=bool(settings.get(key)))

        def toggle(k=key, v=var):
            settings[k] = v.get()
            save()
        ttk.Checkbutton(card, text=text, variable=var, style="Card.TCheckbutton", command=toggle).pack(anchor="w", pady=3)
    vr = ttk.Frame(card, style="Card.TFrame")
    vr.pack(fill="x", pady=4)
    ttk.Label(vr, text="Volume", style="Card.TLabel").pack(side="left")
    vol = tk.Scale(vr, from_=0, to=100, orient="horizontal", bg=CARD, fg=TEXT, highlightthickness=0, troughcolor="#252b3a",
                   command=lambda v: (settings.__setitem__("volume", int(float(v))), save()))
    vol.set(settings.get("volume", 100))
    vol.pack(side="right", fill="x", expand=True, padx=(12, 0))
    lr = ttk.Frame(card, style="Card.TFrame")
    lr.pack(fill="x", pady=4)
    ttk.Label(lr, text="LAN host (join)", style="Card.TLabel").pack(side="left")
    lan_host_var = tk.StringVar(value=str(settings.get("lan_host") or ""))
    lan_host_entry = tk.Entry(lr, textvariable=lan_host_var, bg="#252b3a", fg=TEXT, insertbackground=TEXT,
                              relief="flat", highlightthickness=1, highlightbackground="#394154")
    lan_host_entry.pack(side="right", fill="x", expand=True, padx=(12, 0))
    lan_host_var.trace_add("write", lambda *_: (settings.__setitem__("lan_host", lan_host_var.get().strip()), save()))
    tk.Label(card, text="LAN play requires the same compiled core on both devices. Leave LAN host blank for auto-discovery or enter a host IP.",
             bg=CARD, fg=SUB, justify="left", wraplength=360).pack(anchor="w", pady=(2, 4))
    tip = tk.Label(card, text=L.LAUNCH_TIP, bg=CARD, fg=SUB, justify="left", wraplength=360)
    tip.pack(side="bottom", anchor="w")

    note = ttk.Label(root, text="", style="Note.TLabel", wraplength=820, justify="left")
    note.pack(fill="x", padx=14, pady=(8, 12))

    # --- behaviour
    def disc():
        return settings["discs"].get(settings["game"], "")

    def refresh():
        st = L.status(settings)
        for k, (ok, msg) in st.items():
            rows[k].configure(text=("✓ " if ok else "✗ ") + msg, fg=GOOD if ok else BAD)
        idle = state["proc"] is None
        setup_btn.state(["!disabled"] if idle else ["disabled"])
        ready = all(ok for ok, _ in st.values()) and idle
        for b in (play_btn, local2_btn, lan_join_btn):
            b.state(["!disabled"] if ready else ["disabled"])
        lan_running = not idle and state["lan"] is not None
        lan_host_btn.configure(text="STOP LAN GAME" if lan_running else "HOST ON LAN")
        lan_host_btn.state(["!disabled"] if (lan_running or ready) else ["disabled"])
        for b in game_btns:
            b.configure(state="normal" if idle else "disabled",
                        fg="#1a1205" if game_var.get() == b.cget("value") else TEXT)

    def on_game():
        settings["game"] = game_var.get()
        save()
        refresh()

    def on_choose():
        path = filedialog.askopenfilename(title=f"Choose the {L.SHORT[settings['game']]} disc",
                                          filetypes=[("GameCube disc", "*.iso *.gcm *.rvz *.wia *.7z *.zip"), ("All files", "*.*")])
        if not path:
            return
        try:
            path = str(L.shadowdisc.import_disc(path))
        except Exception as e:  # noqa: BLE001 (any failure is told to the player)
            note.configure(text=f"That disc could not be used: {e}")
            return
        gid = L.disc_game(path)
        if gid in L.GAME_IDS:
            settings["discs"][gid] = path
            settings["game"] = gid
            game_var.set(gid)
            save()
            note.configure(text=f"{L.SHORT[gid]} disc chosen.")
        else:
            note.configure(text="That is not a Shadow the Hedgehog disc.")
        refresh()

    def on_lan_host():
        if state["proc"] is not None and state["lan"] is not None:
            state["stopped"] = True
            if os.name == "nt":
                subprocess.run(["taskkill", "/F", "/T", "/PID", str(state["proc"].pid)],
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                               creationflags=subprocess.CREATE_NO_WINDOW, check=False)
            else:
                state["proc"].terminate()
            return
        on_play(lan="host")

    def on_play(local2=False, lan=None):
        L.write_renderer_settings(settings)
        logs = L.WORK / "logs"
        logs.mkdir(parents=True, exist_ok=True)
        state["log"] = logs / time.strftime("run-%Y%m%d-%H%M%S.log")
        extra = []
        name = os.environ.get("KAMI_LAN_NAME") or socket.gethostname()
        lan_target = str(settings.get("lan_host") or "").strip() or "auto"
        if lan == "host":
            extra = ["--lan-host", "--lan-name", name]
        elif lan == "join":
            extra = ["--lan-join", lan_target, "--lan-name", name]
        env = dict(os.environ, SHADOW_WORK=str(L.WORK))
        env.pop("NIMBUS_LOCAL_2P", None)
        if local2:
            env["NIMBUS_LOCAL_2P"] = "both"  # one window, two players (Eye of Providence)
        if os.name == "nt":
            argv = [sys.executable, "-I", str(L.ROOT / "scripts" / "run.py"), disc(), *extra]
            flags = subprocess.CREATE_NO_WINDOW
        else:
            argv = [str(L.ROOT / "scripts" / "run.sh"), disc(), *extra]
            flags = 0
        with open(state["log"], "w") as log:
            state["proc"] = subprocess.Popen(argv, cwd=L.ROOT, stdout=log, stderr=subprocess.STDOUT, env=env,
                                             creationflags=flags)
        state["lan"] = lan
        game = L.SHORT[settings["game"]]
        if lan == "host":
            note.configure(text=f"Hosting {game} on your local network: waiting for a player with the same compiled core "
                                "to choose JOIN ON LAN. You are player 1. (STOP LAN GAME cancels.)")
        elif lan == "join":
            where = f"at {lan_target}" if lan_target != "auto" else "on your local network"
            note.configure(text=f"Joining {game} {where}… (Both players must use the same compiled core.) You are player 2.")
        else:
            what = " with two players" if local2 else ""
            note.configure(text=f"Playing {game}{what}… (close the game window to come back here)")
        refresh()
        root.after(500, poll)

    def lan_ended():
        try:
            lines = state["log"].read_text(errors="replace").splitlines()
        except (OSError, AttributeError):
            return ""
        progress = ("in step", "in session", "joining", "looking for", "hosting", "joined;")
        for line in reversed(lines):
            if not line.startswith("kami-gc: LAN: "):
                continue
            if any(w in line for w in progress):
                return ""
            return line[len("kami-gc: LAN: "):].replace("LAN: ", "")
        return ""

    def poll():
        p = state["proc"]
        if p is None:
            return
        if p.poll() is None:
            root.after(500, poll)
            return
        rc, lan = p.returncode, state["lan"]
        state["proc"], state["lan"] = None, None
        stopped, state["stopped"] = state["stopped"], False
        ended = lan_ended()
        if lan and stopped:
            note.configure(text="LAN game stopped.")
        elif lan and ended:
            note.configure(text=ended)
        elif rc == 0:
            note.configure(text="Game closed.")
        else:
            try:
                tail = L.stop_lines(state["log"].read_text(errors="replace"), rc)
            except OSError:
                tail = []
            note.configure(text=f"The game stopped (exit {rc}). Log: {state['log']}\n" + "\n".join(tail))
        if L.sync_renderer_settings(settings):
            pm = str(settings.get("pad_menu") or "guide")
            if pm not in {k for k, _ in pm_items}:
                pm_items.append((pm, f"Custom ({pm})"))
                pad_menu.configure(values=[t for _, t in pm_items])
            pad_menu.set(next((t for k, t in pm_items if k == pm), pm_items[0][1]))
        refresh()

    def console_python():
        exe = Path(sys.executable)
        if exe.name.lower() == "pythonw.exe" and exe.with_name("python.exe").is_file():
            return str(exe.with_name("python.exe"))
        if exe.name.lower() == "pyw.exe" and exe.with_name("py.exe").is_file():
            return str(exe.with_name("py.exe"))
        return str(exe)

    def run_logged(title, argv, done):
        dlg = tk.Toplevel(root)
        dlg.title(title)
        dlg.configure(bg=BG)
        dlg.geometry("720x420")
        dlg.transient(root)
        dlg.grab_set()
        frame = ttk.Frame(dlg, style="Card.TFrame", padding=12)
        frame.pack(fill="both", expand=True, padx=12, pady=(12, 6))
        txt = tk.Text(frame, bg=BG, fg=TEXT, insertbackground=TEXT, relief="flat", wrap="word", font=("Consolas", 9))
        sb = ttk.Scrollbar(frame, orient="vertical", command=txt.yview)
        txt.configure(yscrollcommand=sb.set, state="disabled")
        sb.pack(side="right", fill="y")
        txt.pack(side="left", fill="both", expand=True)
        bar = ttk.Frame(dlg)
        bar.pack(fill="x", padx=12, pady=(0, 12))
        close_btn = ttk.Button(bar, text="Close", style="Ghost.TButton", command=dlg.destroy)
        close_btn.pack(side="right")
        close_btn.state(["disabled"])
        dlg.protocol("WM_DELETE_WINDOW", lambda: ("!disabled" in close_btn.state()) and dlg.destroy())

        q = queue.Queue()
        flags = subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0
        env = dict(os.environ, SHADOW_WORK=str(L.WORK), SHADOW_PYTHON=console_python(), PYTHONUNBUFFERED="1")

        def worker():
            out = []
            try:
                p = subprocess.Popen(argv, cwd=L.ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                     text=True, errors="replace", env=env, creationflags=flags)
                for line in p.stdout:
                    out.append(line)
                    q.put(("line", line))
                rc = p.wait()
            except OSError as e:
                msg = f"{e}\n"
                out.append(msg)
                q.put(("line", msg))
                rc = 1
            q.put(("done", (rc, "".join(out))))

        def pump():
            while True:
                try:
                    kind, payload = q.get_nowait()
                except queue.Empty:
                    break
                if kind == "line":
                    txt.configure(state="normal")
                    txt.insert("end", payload)
                    txt.see("end")
                    txt.configure(state="disabled")
                else:
                    rc, full = payload
                    txt.configure(state="normal")
                    txt.insert("end", f"\n{'finished' if rc == 0 else f'failed (exit {rc})'}\n")
                    txt.see("end")
                    txt.configure(state="disabled")
                    close_btn.state(["!disabled"])
                    done(rc, full)
                    return
            if dlg.winfo_exists():
                dlg.after(80, pump)

        threading.Thread(target=worker, daemon=True).start()
        dlg.after(80, pump)

    def on_setup():
        if os.name == "nt":
            argv = ["powershell.exe", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(L.ROOT / "scripts" / "setup.ps1")]
        else:
            argv = [str(L.ROOT / "scripts" / "setup.sh")]
        if L.check_disc(disc())[0]:
            argv.append(disc())

        def done(rc, _out):
            note.configure(text="Set up finished." if rc == 0 else "Set up stopped; the log shows why.")
            refresh()
        run_logged("Setting up", argv, done)

    def on_controls():
        messagebox.showinfo("Controls", "\n".join(f"{k}:  {v}" for k, v in L.CONTROLS[1:]) + "\n\n" + L.LAUNCH_TIP)

    def on_about():
        messagebox.showinfo("About",
                            "Shadow the Hedgehog — native port\n\n"
                            "A static recompilation of the GameCube games (GUPE8P) with the "
                            "Nimbus Lifter (70c9e2c), drawn by Eye of Providence.\n\n"
                            "No game code or assets are included: you supply your own disc.\n"
                            f"License: GPL-3.0-only\n{L.REPO_URL}")

    def on_saves():
        saves = L.WORK / "saves" / settings["game"]
        saves.mkdir(parents=True, exist_ok=True)
        if os.name == "nt":
            os.startfile(saves)  # noqa: S606 (the player's own folder)
        else:
            subprocess.Popen(["xdg-open", str(saves)])

    def on_close():
        if state["proc"] is not None and state["proc"].poll() is None:
            if not messagebox.askyesno("Quit", "A game is running. Close the launcher anyway? The game keeps running."):
                return
        root.destroy()

    root.protocol("WM_DELETE_WINDOW", on_close)
    refresh()
    root.mainloop()
    return 0
