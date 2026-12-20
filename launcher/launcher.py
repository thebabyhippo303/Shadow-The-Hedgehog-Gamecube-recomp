#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 The Shadow the Hedgehog GC Recomp contributors.
"""Graphical launcher for the Shadow the Hedgehog port.

Pick your disc (ISO, NKit ISO, or the 7z/zip it came in), set it up once
(renderer, host and the lifted game, all built into ../work), then PLAY.
Resolution, full screen, vertical sync, volume and the performance overlay
are Eye of Providence settings: the launcher writes them to the renderer's
settings files in ../work/eop/user before each start; the in-game F1 menu
changes the same files.

  launcher.py            open the window
  launcher.py --check    print what is ready and what is missing (no window)
"""
import json
import re
import os
import socket
import subprocess
import sys
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
WORK = Path(os.environ.get("SHADOW_WORK") or ROOT.parent / "work")
sys.path.insert(0, str(ROOT / "scripts"))
import shadowdisc  # noqa: E402
import run as shadowrun  # noqa: E402  (the host, renderer and core a game start uses, any system)

WINDOWS = os.name == "nt"

SETTINGS = WORK / "launcher-settings.json"
EOP_USER = WORK / "eop" / "user"
REPO_URL = "https://github.com/thebabyhippo303/Shadow-The-Hedgehog-Gamecube-recomp"   # this port's own repository (never another game's)
# The three games, in the order the launcher shows them (shadowdisc.GAMES holds their titles and main.dol digests).
GAME_IDS = ("GUPE8P",)
SHORT = {"GUPE8P": "Shadow the Hedgehog"}
DEFAULTS = {"game": "GUPE8P", "discs": {}, "scale": 2, "pad_menu": "guide", "fullscreen": False, "vsync": False, "overlay": True, "volume": 100, "lan_host": ""}
SCALES = [(1, "1x  640 x 480 (original)"), (2, "2x  1280 x 960"), (3, "3x  1920 x 1440"),
          (4, "4x  2560 x 1920"), (5, "5x  3200 x 2400"), (6, "6x  3840 x 2880")]
PAD_MENUS = [
    ("guide", "Guide / Home (default)"),
    ("back", "Back / View / Select"),
    ("leftstick", "Left stick (L3)"),
    ("rightstick", "Right stick (R3)"),
    ("misc1", "Share / Capture"),
    ("none", "Back + Start only"),
]
CONTROLS = [
    ("Keyboard / Pad", "GameCube / Host"),
    ("Arrow keys", "Control stick"),
    ("X", "A"),
    ("Z", "B"),
    ("C / S", "X / Y"),
    ("D", "Z"),
    ("Q / W", "L / R"),
    ("I / J / K / L", "C-stick"),
    ("T / F / G / H", "D-pad"),
    ("Return", "Start"),
    ("F1 / Escape", "Renderer menu: video, audio, controls, saves"),
    ("Back + Start (pad)", "Renderer menu on any controller / Steam Deck"),
    ("Controller menu", "Single-button menu shortcut (chosen in Settings)"),
    ("F3", "Performance overlay"),
    ("F11", "Full screen"),
]
LAN_HOST_TIP = ("Play with someone on your local network: they choose JOIN ON LAN with the same game, disc, "
                "and compiled core (mismatched cores stop cleanly before play). You are player 1, and the "
                "other player plays on a copy of your memory card.")
LAN_JOIN_TIP = ("Join a game hosted on your local network with HOST ON LAN (both players must use the same "
                "game, disc, and compiled core; mismatched cores stop cleanly). Leave LAN host blank for "
                "automatic discovery, or enter the host's IP to connect directly. You are player 2; your "
                "own memory card is not used or changed.")
LAN_TARGET_TIP = ("Optional host IP (or IP:port) for JOIN ON LAN when a firewall blocks broadcast discovery. "
                  "Leave blank for automatic discovery.")
LOCAL2_TIP = ("Two players in one window. Controller 1 is player 1 and controller 2 is player 2; with one "
              "controller the keyboard is player 2. Choose the game's two-player mode in its menus.")
PAD_MENU_TIP = ("Single controller button that opens the in-game Eye of Providence menu. "
                "Pressing Back (View/Select) + Start together always opens it too.")

LAUNCH_TIP = ("Keys follow the GameCube pad (Controls lists them). On a controller or Steam Deck, "
              "Back + Start opens the in-game menu. LAN play requires the same compiled core on both devices.")


def disc_game(path):
    """The game ID of a disc image, or None."""
    try:
        return shadowdisc.game_id(path) if path and shadowdisc.is_disc(path) else None
    except OSError:
        return None


def read_renderer_pad_menu():
    """The padkey:menu button saved in Eye of Providence's settings.ini, if any."""
    path = EOP_USER / "settings.ini"
    if path.is_file():
        for line in path.read_text(errors="replace").splitlines():
            if line.startswith("padkey:menu="):
                return line.split("=", 1)[1].strip()
    return ""


def load_settings():
    s = dict(DEFAULTS)
    raw = {}
    try:
        raw = json.loads(SETTINGS.read_text())
    except (OSError, ValueError):
        pass
    s.update(raw)
    if "pad_menu" not in raw:
        eop_pm = read_renderer_pad_menu()
        if eop_pm:
            s["pad_menu"] = eop_pm
    s["discs"] = dict(s.get("discs") or {})
    old = s.pop("disc", "")  # one disc per game now: an earlier launcher kept a single one
    for path in [old, *map(str, sorted([*(WORK / "disc").glob("*.iso"), *(WORK / "disc").glob("*.gcm")]))]:
        gid = disc_game(path)  # the discs setup.sh staged, as run.sh uses them
        if gid in GAME_IDS and not s["discs"].get(gid):
            s["discs"][gid] = path
    if s.get("game") not in GAME_IDS:
        s["game"] = GAME_IDS[0]
    return s


def save_settings(s):
    WORK.mkdir(parents=True, exist_ok=True)
    SETTINGS.write_text(json.dumps(s, indent=2) + "\n")


def find_eop():
    if WINDOWS:
        return shadowrun.renderer_library(WORK)
    cands = [os.environ.get("EOP_LIB", ""),
             # the newest downloaded release first (version order: 0.1.10 after 0.1.9)
             *sorted(map(str, WORK.glob("eye-of-providence-*-linux-x86_64/lib/libsagas_live_graphics.so")),
                     key=lambda p: [int(n) for n in re.findall(r"\d+", Path(p).parents[1].name)], reverse=True),
             str(WORK / "eye-of-providence/build/renderer/base/native/sagas/libsagas_live_graphics.so"),
             str(Path.home() / "eye-of-providence-public/build/renderer/base/native/sagas/libsagas_live_graphics.so")]
    return next((Path(c) for c in cands if c and Path(c).is_file()), None)


_core_cache = {}


def core_symbols_ok(core):
    """The lift has the Direct GX hooks (a lift without them is a stale one)."""
    key = (str(core), core.stat().st_mtime)
    if key not in _core_cache:
        try:
            if WINDOWS:
                raise OSError("no nm")
            out = subprocess.run(["nm", "-D", "--defined-only", str(core)], capture_output=True, text=True).stdout
            names = {line.split()[-1] for line in out.splitlines() if line.split()}
            _core_cache[key] = "nimbus_gx_stream" in names
        except OSError:
            _core_cache[key] = True  # no nm: run.sh decides
    return _core_cache[key]


def find_core(gid):
    """(core, kind) for a game, as run.sh / run.py picks it: a core you supplied, else a Nimbus Lifter lift."""
    pat = "*.dll" if WINDOWS else "*.so"
    for kind, d in (("supplied", WORK / gid / "core"), ("lift", WORK / gid / "ppc" / "native")):
        cores = sorted(d.glob(pat))
        if cores:
            return (cores[0], kind) if core_symbols_ok(cores[0]) else (None, "stale")
    return None, None


def lift_optimization(gid):
    """The compiler optimisation of the game's lift in work/<id>/ppc ("O0".."O3"), or None if unknown."""
    try:
        return json.loads((WORK / gid / "ppc" / "result.json").read_text()).get("optimization")
    except (OSError, ValueError):
        return None


def renderer_name(lib):
    where = "included" if ROOT in lib.parents else "release"
    for part in lib.parts:
        for plat in ("-linux-x86_64", "-windows-x86_64"):
            if part.startswith("eye-of-providence-") and part.endswith(plat):
                return f"Eye of Providence {part[len('eye-of-providence-'):-len(plat)]} ({where})"
    return f"Eye of Providence (local build: {lib.parents[5].name if len(lib.parents) > 5 else lib.parent})"


_disc_cache = {}


def stop_lines(log_text, rc):
    """What to show when a game ends with an error: the host's crash report or loud stop, else the log's last lines."""
    lines = log_text.strip().splitlines()
    for line in reversed(lines):
        if line.startswith("crash: "):
            return [line]
    if rc == 2:  # a loud stop: its reason is the host's last own line
        for line in reversed(lines):
            if line.startswith("kami-gc: "):
                return [line[len("kami-gc: "):]]
    return lines[-3:]


def check_disc(path):
    if not path:
        return False, "no disc chosen"
    p = Path(path)
    if not p.is_file():
        return False, f"{p} is missing"
    key = (str(p), p.stat().st_mtime)
    if key not in _disc_cache:
        _disc_cache[key] = shadowdisc.check(p) if shadowdisc.is_disc(p) else (False, "not a GameCube disc image")
    return _disc_cache[key]


def status(settings):
    gid = settings["game"]
    disc = settings["discs"].get(gid, "")
    disc_ok, disc_msg = check_disc(disc)
    if disc_ok and disc_game(disc) != gid:
        disc_ok, disc_msg = False, f"that disc is {disc_game(disc)}, not {SHORT[gid]} ({gid})"
    host = shadowrun.host_program() or ROOT / "build" / ("kami-gc.exe" if WINDOWS else "kami-gc")
    (core, kind), eop = find_core(gid), find_eop()
    opt = lift_optimization(gid)
    if core and kind == "supplied":
        game = (True, f"core you supplied: {core.name}")
    elif core:
        ready = opt in ("O2", "O3")
        game = (ready, f"Native core: {core.name} (-{opt})" if ready else
                "Run Set up to rebuild from the cached source")
    elif kind == "stale":
        game = (False, f"an older lift: remove work/{gid}/ppc, then Set up")
    elif (ROOT / "lift" / gid / "lift-profile.json").is_file():
        game = (False, "not lifted yet (Set up)")
    else:
        game = (False, f"no core: no lift profile for {gid} yet; put its core in work/{gid}/core")
    return {
        "disc": (disc_ok, disc_msg),
        "renderer": (eop is not None, renderer_name(eop) if eop else "Eye of Providence not installed (Set up)"),
        "host": (host.is_file(), ("built" if host.parent.name == "build" else "included") if host.is_file()
                 else "not built (Set up)"),
        "game": game,
    }


def write_renderer_settings(s):
    """Merge the launcher's choices into the renderer's own settings files."""
    EOP_USER.mkdir(parents=True, exist_ok=True)

    def merge(path, values):
        cur = {}
        if path.is_file():
            for line in path.read_text().splitlines():
                if "=" in line:
                    k, v = line.split("=", 1)
                    cur[k] = v
        cur.update({k: str(v) for k, v in values.items()})
        path.write_text("".join(f"{k}={v}\n" for k, v in sorted(cur.items())))
    merge(EOP_USER / "settings.ini", {"scale": int(s["scale"]), "fullscreen": int(bool(s["fullscreen"])),
                                      "vsync": int(bool(s["vsync"])), "audio_volume": int(s["volume"]),
                                      "padkey:menu": str(s.get("pad_menu") or "guide")})
    rows = int(bool(s["overlay"]))
    merge(EOP_USER / "performance.ini", {k: rows for k in ("fps", "speed", "maximum", "load", "frametime", "vi", "resolution")})


def sync_renderer_settings(s):
    """Keep in-game menu rebinds of padkey:menu in step when a game closes."""
    eop_pm = read_renderer_pad_menu()
    if eop_pm and eop_pm != s.get("pad_menu"):
        s["pad_menu"] = eop_pm
        save_settings(s)
        return True
    return False


def check_main():
    s = load_settings()
    ready = True
    for gid in GAME_IDS:
        st = status(dict(s, game=gid))
        print(f"{SHORT[gid]} ({gid})")
        for k, (ok, msg) in st.items():
            print(f"  {k:9} {'ready' if ok else 'MISSING':8} {msg}")
        ready = ready and all(ok for ok, _ in st.values())
    return 0 if ready else 1


def gui_main():
    try:
        import gi
    except ImportError:  # no GTK (Windows): the same window drawn with Tk
        sys.path.insert(0, str(Path(__file__).resolve().parent))  # (python -I leaves this folder out)
        import launcher_tk
        return launcher_tk.main(sys.modules[__name__])
    gi.require_version("Gtk", "3.0")
    gi.require_version("GdkPixbuf", "2.0")
    from gi.repository import GdkPixbuf, GLib, Gtk, Gdk

    css = b"""
    window { background: #10131c; color: #e8ecf4; }
    .card { background: #1a1f2c; border-radius: 12px; padding: 16px; }
    .title { font-size: 20px; font-weight: 800; }
    .sub { color: #9aa4b8; }
    .ok { color: #57d38c; } .bad { color: #ff7a6b; }
    .play { background: #f5a623; color: #1a1205; font-size: 18px; font-weight: 800; border-radius: 10px; padding: 12px 28px; }
    .play:disabled { background: #4a4f5c; color: #8a90a0; }
    .ghost { background: transparent; border: 1px solid #3a4256; color: #e8ecf4; border-radius: 8px; }
    .ghost:checked { background: #f5a623; border-color: #f5a623; color: #1a1205; }
    """
    prov = Gtk.CssProvider()
    prov.load_from_data(css)
    Gtk.StyleContext.add_provider_for_screen(Gdk.Screen.get_default(), prov, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION)

    class Launcher(Gtk.Window):
        def __init__(self):
            super().__init__(title="Shadow the Hedgehog")
            self.set_default_size(760, 560)
            self.set_position(Gtk.WindowPosition.CENTER)
            self.settings = load_settings()
            self.proc = None
            self.lan_mode = None  # "host" / "join" while a LAN game runs
            self.lan_stopped = False  # STOP LAN GAME was pressed
            self.log_path = None
            outer = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=14, margin=18)
            self.add(outer)

            head = Gtk.Box(spacing=16)
            head.get_style_context().add_class("card")
            self.cover = Gtk.Image()
            head.pack_start(self.cover, False, False, 0)
            titles = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=4)
            t = Gtk.Label(label="Shadow the Hedgehog", xalign=0)
            t.get_style_context().add_class("title")
            sub = Gtk.Label(label="GameCube · native port · Eye of Providence renderer", xalign=0)
            sub.get_style_context().add_class("sub")
            titles.pack_start(t, False, False, 0)
            titles.pack_start(sub, False, False, 0)
            picker = Gtk.Box(spacing=6)
            self.game_btns = {}
            group = None
            for gid in GAME_IDS:
                b = Gtk.RadioButton.new_with_label_from_widget(group, SHORT[gid])
                group = group or b
                b.set_mode(False)  # drawn as a toggle button, not a radio dot
                b.get_style_context().add_class("ghost")
                b.set_active(gid == self.settings["game"])
                b.connect("toggled", self.on_game, gid)
                picker.pack_start(b, False, False, 0)
                self.game_btns[gid] = b
            titles.pack_start(picker, False, False, 6)
            head.pack_start(titles, True, True, 0)
            self.play_btn = Gtk.Button(label="▶  PLAY")
            self.play_btn.get_style_context().add_class("play")
            self.play_btn.connect("clicked", self.on_play)
            self.local2_btn = Gtk.Button(label="LOCAL 2 PLAYERS")
            self.local2_btn.get_style_context().add_class("ghost")
            self.local2_btn.set_tooltip_text(LOCAL2_TIP)
            self.local2_btn.connect("clicked", self.on_play, True)
            plays = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=6)
            plays.pack_start(self.play_btn, False, False, 0)
            plays.pack_start(self.local2_btn, False, False, 0)
            lan = Gtk.Box(spacing=6, homogeneous=True)
            self.lan_host_btn = Gtk.Button(label="HOST ON LAN")
            self.lan_join_btn = Gtk.Button(label="JOIN ON LAN")
            for b, tip, cb in ((self.lan_host_btn, LAN_HOST_TIP, self.on_lan_host), (self.lan_join_btn, LAN_JOIN_TIP, self.on_lan_join)):
                b.get_style_context().add_class("ghost")
                b.set_tooltip_text(tip)
                b.connect("clicked", cb)
                lan.pack_start(b, True, True, 0)
            plays.pack_start(lan, False, False, 0)
            head.pack_end(plays, False, False, 0)
            outer.pack_start(head, False, False, 0)

            body = Gtk.Box(spacing=14)
            outer.pack_start(body, True, True, 0)
            body.pack_start(self.status_card(), True, True, 0)
            body.pack_start(self.settings_card(), True, True, 0)

            self.msg = Gtk.Label(label="", xalign=0, wrap=True)
            self.msg.get_style_context().add_class("sub")
            outer.pack_start(self.msg, False, False, 0)
            self.refresh()

        # --- cards
        def status_card(self):
            card = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8)
            card.get_style_context().add_class("card")
            lab = Gtk.Label(label="SETUP", xalign=0)
            lab.get_style_context().add_class("sub")
            card.pack_start(lab, False, False, 0)
            self.rows = {}
            grid = Gtk.Grid(column_spacing=12, row_spacing=6)
            for i, (key, name) in enumerate((("disc", "Disc"), ("renderer", "Renderer"), ("host", "Host"), ("game", "Game"))):
                grid.attach(Gtk.Label(label=name, xalign=0), 0, i, 1, 1)
                val = Gtk.Label(label="", xalign=0, wrap=True, max_width_chars=34)
                grid.attach(val, 1, i, 1, 1)
                self.rows[key] = val
            card.pack_start(grid, False, False, 0)
            btns = Gtk.Box(spacing=8)
            for label, cb in (("Choose disc…", self.on_choose), ("Set up…", self.on_setup)):
                b = Gtk.Button(label=label)
                b.get_style_context().add_class("ghost")
                b.connect("clicked", cb)
                btns.pack_start(b, False, False, 0)
            card.pack_start(btns, False, False, 4)
            more = Gtk.Box(spacing=8)
            for label, cb in (("Controls", self.on_controls), ("Saves folder", self.on_saves), ("About", self.on_about)):
                b = Gtk.Button(label=label)
                b.get_style_context().add_class("ghost")
                b.connect("clicked", cb)
                more.pack_start(b, False, False, 0)
            card.pack_end(more, False, False, 0)
            return card

        def settings_card(self):
            card = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=10)
            card.get_style_context().add_class("card")
            lab = Gtk.Label(label="SETTINGS", xalign=0)
            lab.get_style_context().add_class("sub")
            card.pack_start(lab, False, False, 0)

            row = Gtk.Box(spacing=10)
            row.pack_start(Gtk.Label(label="Internal resolution", xalign=0), True, True, 0)
            self.scale = Gtk.ComboBoxText()
            for k, text in SCALES:
                self.scale.append(str(k), text)
            self.scale.set_active_id(str(self.settings.get("scale", 2)))
            self.scale.connect("changed", lambda c: self.set("scale", int(c.get_active_id())))
            row.pack_end(self.scale, False, False, 0)
            card.pack_start(row, False, False, 0)

            row = Gtk.Box(spacing=10)
            row.pack_start(Gtk.Label(label="Controller menu", xalign=0), True, True, 0)
            self.pad_menu = Gtk.ComboBoxText()
            for k, text in PAD_MENUS:
                self.pad_menu.append(k, text)
            cur_pm = str(self.settings.get("pad_menu") or "guide")
            if cur_pm not in {k for k, _ in PAD_MENUS}:
                self.pad_menu.append(cur_pm, f"Custom ({cur_pm})")
            self.pad_menu.set_active_id(cur_pm)
            self.pad_menu.set_tooltip_text(PAD_MENU_TIP)
            self.pad_menu.connect("changed", lambda c: c.get_active_id() and self.set("pad_menu", c.get_active_id()))
            row.pack_end(self.pad_menu, False, False, 0)
            card.pack_start(row, False, False, 0)

            for key, text in (("fullscreen", "Full screen"), ("vsync", "Vertical sync"), ("overlay", "Performance overlay (F3)")):
                row = Gtk.Box(spacing=10)
                row.pack_start(Gtk.Label(label=text, xalign=0), True, True, 0)
                sw = Gtk.Switch(active=bool(self.settings.get(key)))
                sw.connect("notify::active", lambda w, _p, k=key: self.set(k, w.get_active()))
                row.pack_end(sw, False, False, 0)
                card.pack_start(row, False, False, 0)

            row = Gtk.Box(spacing=10)
            row.pack_start(Gtk.Label(label="Volume", xalign=0), False, False, 0)
            vol = Gtk.Scale.new_with_range(Gtk.Orientation.HORIZONTAL, 0, 100, 5)
            vol.set_value(int(self.settings.get("volume", 100)))
            vol.connect("value-changed", lambda w: self.set("volume", int(w.get_value())))
            row.pack_start(vol, True, True, 0)
            card.pack_start(row, False, False, 0)

            row = Gtk.Box(spacing=10)
            row.pack_start(Gtk.Label(label="LAN host (join)", xalign=0), False, False, 0)
            self.lan_host_entry = Gtk.Entry()
            self.lan_host_entry.set_placeholder_text("auto (or host IP)")
            self.lan_host_entry.set_text(str(self.settings.get("lan_host") or ""))
            self.lan_host_entry.set_tooltip_text(LAN_TARGET_TIP)
            self.lan_host_entry.connect("changed", lambda e: self.set("lan_host", e.get_text().strip()))
            row.pack_end(self.lan_host_entry, True, True, 0)
            card.pack_start(row, False, False, 0)

            tip = Gtk.Label(label=LAUNCH_TIP, xalign=0, wrap=True, max_width_chars=40)
            tip.get_style_context().add_class("sub")
            card.pack_end(tip, False, False, 0)
            return card

        # --- state
        def set(self, key, value):
            self.settings[key] = value
            save_settings(self.settings)

        def disc(self):
            return self.settings["discs"].get(self.settings["game"], "")

        def set_disc(self, path):
            gid = disc_game(path)
            if gid in GAME_IDS:  # a disc goes to its own game, which the launcher then shows
                self.settings["discs"][gid] = path
                self.settings["game"] = gid
                save_settings(self.settings)
                self.game_btns[gid].set_active(True)

        def on_game(self, btn, gid):
            if btn.get_active() and self.settings["game"] != gid:
                self.set("game", gid)
                self.note("")
                self.refresh()

        def refresh(self):
            st = status(self.settings)
            for key, (ok, msg) in st.items():
                lab = self.rows[key]
                lab.set_text(("✓ " if ok else "✗ ") + msg)
                ctx = lab.get_style_context()
                ctx.remove_class("ok")
                ctx.remove_class("bad")
                ctx.add_class("ok" if ok else "bad")
            self.play_btn.set_sensitive(all(ok for ok, _ in st.values()) and self.proc is None)
            self.local2_btn.set_sensitive(self.play_btn.get_sensitive())
            self.lan_join_btn.set_sensitive(self.play_btn.get_sensitive())
            # While a LAN game runs (or waits for its player) the host button stops it.
            lan_running = self.proc is not None and self.lan_mode is not None
            self.lan_host_btn.set_label("STOP LAN GAME" if lan_running else "HOST ON LAN")
            self.lan_host_btn.set_sensitive(lan_running or self.play_btn.get_sensitive())
            for b in self.game_btns.values():
                b.set_sensitive(self.proc is None)
            disc = self.disc()
            if st["disc"][0]:
                try:
                    png, _ = shadowdisc.banner(disc)
                    loader = GdkPixbuf.PixbufLoader.new_with_type("png")
                    loader.write(png)
                    loader.close()
                    self.cover.set_from_pixbuf(loader.get_pixbuf().scale_simple(192, 64, GdkPixbuf.InterpType.NEAREST))
                except (ValueError, KeyError, OSError, GLib.Error):
                    self.cover.clear()
            else:
                self.cover.clear()

        def note(self, text):
            self.msg.set_text(text)

        # --- actions
        def run_logged(self, title, argv, done):
            dlg = Gtk.Dialog(title=title, transient_for=self, modal=True)
            dlg.set_default_size(720, 420)
            buf = Gtk.TextBuffer()
            view = Gtk.TextView(buffer=buf, editable=False, monospace=True)
            sc = Gtk.ScrolledWindow()
            sc.add(view)
            dlg.get_content_area().pack_start(sc, True, True, 0)
            close = dlg.add_button("Close", Gtk.ResponseType.CLOSE)
            close.set_sensitive(False)
            dlg.show_all()

            def append(text):
                buf.insert(buf.get_end_iter(), text)
                view.scroll_to_iter(buf.get_end_iter(), 0, False, 0, 0)
                return False

            def worker():
                p = subprocess.Popen(argv, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                     env=dict(os.environ, SHADOW_WORK=str(WORK)))
                out = []
                for line in p.stdout:
                    out.append(line)
                    GLib.idle_add(append, line)
                rc = p.wait()
                GLib.idle_add(append, f"\n{'finished' if rc == 0 else f'failed (exit {rc})'}\n")
                GLib.idle_add(close.set_sensitive, True)
                GLib.idle_add(done, rc, "".join(out))
            threading.Thread(target=worker, daemon=True).start()
            dlg.run()
            dlg.destroy()

        def on_choose(self, _b):
            dlg = Gtk.FileChooserDialog(title=f"Choose your {shadowdisc.GAMES[self.settings['game']][0]} disc", transient_for=self, action=Gtk.FileChooserAction.OPEN)
            dlg.add_buttons("Cancel", Gtk.ResponseType.CANCEL, "Open", Gtk.ResponseType.OK)
            f = Gtk.FileFilter()
            f.set_name("GameCube disc or archive (iso, gcm, rvz, wia, 7z, zip)")
            for pat in ("*.iso", "*.ISO", "*.gcm", "*.rvz", "*.RVZ", "*.wia", "*.7z", "*.zip"):
                f.add_pattern(pat)
            dlg.add_filter(f)
            path = dlg.get_filename() if dlg.run() == Gtk.ResponseType.OK else None
            dlg.destroy()
            if not path:
                return
            if shadowdisc.is_disc(path):
                self.set_disc(path)
                ok, msg = check_disc(path)
                self.note(("Disc ready: " if ok else "Wrong disc: ") + msg)
                self.refresh()
                return

            def done(rc, out):
                lines = [l for l in out.splitlines() if l.startswith("/")]
                if rc == 0 and lines:
                    self.set_disc(lines[-1])
                self.note("Disc unpacked into the work folder." if rc == 0 else "That archive did not hold the right disc.")
                self.refresh()
            self.run_logged("Unpacking the disc", [sys.executable, "-I", str(ROOT / "scripts/shadowdisc.py"), "import", path], done)

        def on_setup(self, _b):
            argv = [str(ROOT / "scripts/setup.sh")]
            if check_disc(self.disc())[0]:
                argv.append(self.disc())

            def done(rc, _out):
                self.note("Set up finished." if rc == 0 else "Set up stopped; the log shows why.")
                self.refresh()
            self.run_logged("Setting up", argv, done)

        def on_lan_host(self, _b):
            if self.proc is not None and self.lan_mode is not None:
                self.lan_stopped = True
                self.proc.terminate()  # the launcher's own game process
                return
            self.on_play(_b, lan="host")

        def on_lan_join(self, _b):
            self.on_play(_b, lan="join")

        def on_play(self, _b, local2=False, lan=None):
            write_renderer_settings(self.settings)
            logs = WORK / "logs"
            logs.mkdir(parents=True, exist_ok=True)
            self.log_path = logs / time.strftime("run-%Y%m%d-%H%M%S.log")
            log = open(self.log_path, "w")
            env = dict(os.environ, SHADOW_WORK=str(WORK))
            env.pop("NIMBUS_LOCAL_2P", None)
            if local2:
                env["NIMBUS_LOCAL_2P"] = "both"  # one window, two players (Eye of Providence)
            argv = [str(ROOT / "scripts/run.sh"), self.disc()]
            name = os.environ.get("KAMI_LAN_NAME") or socket.gethostname()
            lan_target = str(self.settings.get("lan_host") or "").strip() or "auto"
            if lan == "host":
                argv += ["--lan-host", "--lan-name", name]
            elif lan == "join":
                argv += ["--lan-join", lan_target, "--lan-name", name]
            self.lan_mode = lan
            self.proc = subprocess.Popen(argv, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT, env=env)
            log.close()
            game = SHORT[self.settings['game']]
            if lan == "host":
                self.note(f"Hosting {game} on your local network: waiting for a player with the same compiled core "
                          "to choose JOIN ON LAN. You are player 1. (STOP LAN GAME cancels.)")
            elif lan == "join":
                where = f"at {lan_target}" if lan_target != "auto" else "on your local network"
                self.note(f"Joining {game} {where}… (Both players must use the same compiled core.) You are player 2.")
            else:
                what = " with two players" if local2 else ""
                self.note(f"Playing {game}{what}… (close the game window to come back here)")
            self.refresh()
            GLib.timeout_add(500, self.poll_game)

        def lan_ended(self):
            """The LAN line of the last game log that says why the session ended, if any."""
            try:
                lines = self.log_path.read_text(errors="replace").splitlines()
            except (OSError, AttributeError):
                return ""
            progress = ("in step", "in session", "joining", "looking for", "hosting", "joined;")
            for line in reversed(lines):
                if not line.startswith("kami-gc: LAN: "):
                    continue
                if any(w in line for w in progress):
                    return ""  # no reason recorded: the game was stopped
                return line[len("kami-gc: LAN: "):].replace("LAN: ", "")
            return ""

        def poll_game(self):
            if self.proc is None or self.proc.poll() is None:
                return True
            rc = self.proc.returncode
            self.proc = None
            lan, self.lan_mode = self.lan_mode, None
            ended = self.lan_ended()
            stopped, self.lan_stopped = self.lan_stopped, False
            if lan and stopped:
                self.note("LAN game stopped.")
            elif lan and ended:
                self.note(ended)
            elif rc == 0:
                self.note("Game closed.")
            else:
                tail = stop_lines(self.log_path.read_text(errors="replace"), rc) if self.log_path else []
                self.note(f"The game stopped (exit {rc}). Log: {self.log_path}\n" + "\n".join(tail))
            if sync_renderer_settings(self.settings):
                pm = str(self.settings.get("pad_menu") or "guide")
                if not self.pad_menu.set_active_id(pm):
                    self.pad_menu.append(pm, f"Custom ({pm})")
                    self.pad_menu.set_active_id(pm)
            self.refresh()
            return False

        def on_controls(self, _b):
            dlg = Gtk.Dialog(title="Controls", transient_for=self, modal=True)
            grid = Gtk.Grid(column_spacing=18, row_spacing=6, margin=16)
            for i, (k, v) in enumerate(CONTROLS):
                a = Gtk.Label(label=k, xalign=0)
                if i == 0:
                    a.get_style_context().add_class("sub")
                grid.attach(a, 0, i, 1, 1)
                b = Gtk.Label(label=v, xalign=0)
                if i == 0:
                    b.get_style_context().add_class("sub")
                grid.attach(b, 1, i, 1, 1)
            tip = Gtk.Label(label=LAUNCH_TIP, xalign=0, wrap=True, max_width_chars=60)
            grid.attach(tip, 0, len(CONTROLS), 2, 1)
            dlg.get_content_area().pack_start(grid, True, True, 0)
            dlg.add_button("Close", Gtk.ResponseType.CLOSE)
            dlg.show_all()
            dlg.run()
            dlg.destroy()

        def on_saves(self, _b):
            saves = WORK / "saves" / self.settings["game"]
            saves.mkdir(parents=True, exist_ok=True)
            subprocess.Popen(["xdg-open", str(saves)])

        def on_about(self, _b):
            dlg = Gtk.AboutDialog(transient_for=self, modal=True)
            dlg.set_program_name("Shadow the Hedgehog — native port")
            dlg.set_comments("A static recompilation of the GameCube games (GUPE8P) with the Nimbus Lifter (70c9e2c), "
                             "drawn by Eye of Providence. No game code or assets are included: you supply your own disc.")
            dlg.set_license_type(Gtk.License.GPL_3_0_ONLY)
            if REPO_URL:
                dlg.set_website(REPO_URL)
            dlg.run()
            dlg.destroy()

    win = Launcher()
    win.connect("destroy", Gtk.main_quit)
    win.show_all()
    Gtk.main()
    return 0


if __name__ == "__main__":
    sys.exit(check_main() if "--check" in sys.argv[1:] else gui_main())
