"""Local source selection and cancellable identification window."""
from datetime import datetime, timezone
import hashlib
from pathlib import Path
import queue
import threading
import tkinter as tk
from tkinter import filedialog, ttk

from .identify import check_game_files
from .cache_reader import Cancelled, SourceError
from .dependencies import SETUP_PATHS, decoder_tools, save_dependencies, world_dependencies
from .space_theme import COLORS, INSTALLER_NAME, SpaceHeader, apply_theme


class InstallerWindow(ttk.Frame):
    def __init__(self, master, project_root):
        self.theme = apply_theme(master)
        super().__init__(master, padding=24)
        self.project_root = Path(project_root)
        self.events = queue.Queue(maxsize=64)
        self.cancel_requested = threading.Event()
        self.worker = None
        self.closing = False
        self.result = None
        self.checked_selection = None
        self.prepared = None
        self.operation = "check"
        self.xbox = tk.StringVar()
        self.pc = tk.StringVar()
        self.message = tk.StringVar(value="Choose your Xbox backup and PC game files to begin.")
        self.detail = tk.StringVar(value="19 multiplayer maps · 4 actor slots · up to 2 local players")
        self.pack(fill="both", expand=True)
        self.columnconfigure(0, weight=1)
        self.rowconfigure(5, weight=1)
        self.header = SpaceHeader(self)
        self.header.grid(row=0, column=0, sticky="ew", pady=(0, 20))
        sources = ttk.LabelFrame(self, text="Game files", padding=16)
        sources.grid(row=2, column=0, sticky="ew")
        sources.columnconfigure(1, weight=1)
        self.source_controls = []
        for row, label, variable in ((0, "Xbox CE backup", self.xbox), (1, "PC maps folder", self.pc)):
            ttk.Label(sources, text=label, style="Panel.TLabel").grid(row=row, column=0, sticky="w", padx=(0, 14), pady=6)
            entry = ttk.Entry(sources, textvariable=variable, width=54)
            entry.grid(row=row, column=1, sticky="ew", pady=6)
            button = ttk.Button(sources, text="Folder…", command=lambda v=variable: self.browse(v))
            button.grid(row=row, column=2, padx=(10, 0), pady=6)
            self.source_controls += [entry, button]
            if row == 0:
                image_button = ttk.Button(sources, text="Image…", command=self.browse_image)
                image_button.grid(row=row, column=3, padx=(6, 0), pady=6)
                self.source_controls.append(image_button)
        ttk.Label(sources, text="Build locally from your own Xbox backup image and PC maps folder.", style="Panel.TLabel").grid(row=2, column=0, columnspan=4, sticky="w", pady=(10, 0))
        actions = ttk.Frame(self)
        actions.grid(row=3, column=0, sticky="ew", pady=16)
        self.check_button = ttk.Button(actions, text="Check game files", command=self.start_check, style="Primary.TButton")
        self.check_button.pack(side="left")
        self.cancel_button = ttk.Button(actions, text="Cancel", command=self.cancel, state="disabled")
        self.cancel_button.pack(side="left", padx=8)
        self.setup_button = ttk.Button(actions, text="Build setup", command=self.show_setup)
        self.setup_button.pack(side="left")
        self.build_button = ttk.Button(actions, text="Build playtest", command=self.start_build, state="disabled")
        self.build_button.pack(side="right")
        self.convert_button = ttk.Button(actions, text="Prepare Saturn maps", command=self.start_conversion, state="disabled")
        self.convert_button.pack(side="right", padx=8)
        status = ttk.Frame(self)
        status.grid(row=4, column=0, sticky="ew", pady=(0, 12))
        status.columnconfigure(0, weight=1)
        ttk.Label(status, textvariable=self.message, wraplength=820, style="Status.TLabel").grid(row=0, column=0, sticky="w")
        self.progress = ttk.Progressbar(status, mode="determinate", maximum=24)
        self.progress.grid(row=1, column=0, sticky="ew", pady=8)
        ttk.Label(status, textvariable=self.detail, wraplength=820, style="Muted.TLabel").grid(row=2, column=0, sticky="w")
        table = ttk.Frame(self)
        table.grid(row=5, column=0, sticky="nsew")
        table.columnconfigure(0, weight=1)
        table.rowconfigure(0, weight=1)
        self.rows = ttk.Treeview(table, columns=("edition", "file", "status"), show="headings", height=10)
        for key, label, width in (("edition", "Source", 95), ("file", "Required game file", 220), ("status", "Result", 390)):
            self.rows.heading(key, text=label)
            self.rows.column(key, width=width, minwidth=70, stretch=key != "edition")
        self.rows.grid(row=0, column=0, sticky="nsew")
        scroll = ttk.Scrollbar(table, orient="vertical", command=self.rows.yview)
        scroll.grid(row=0, column=1, sticky="ns")
        self.rows.configure(yscrollcommand=scroll.set)
        ttk.Label(self, text="An Xbox backup image lets you prepare the maps, original menu assets and gameplay data. Choose a maps folder to prepare the maps alone.", wraplength=820, style="Muted.TLabel").grid(row=6, column=0, sticky="w", pady=(16, 6))
        ttk.Label(self, text="Unofficial homebrew project · Files and reports stay local", style="Quiet.TLabel").grid(row=7, column=0, sticky="w")
        master.protocol("WM_DELETE_WINDOW", self.close)
        self.after(50, self.drain)

    def browse(self, variable):
        value = filedialog.askdirectory(parent=self.winfo_toplevel(), title="Choose game-file folder", mustexist=True)
        if value:
            variable.set(value)

    def browse_image(self):
        value = filedialog.askopenfilename(parent=self.winfo_toplevel(), title="Choose Xbox backup image",
                                           filetypes=(("Xbox backup image", "*.iso"),))
        if value:
            self.xbox.set(value)

    def show_setup(self):
        if self.worker and self.worker.is_alive():
            return
        try:
            config = world_dependencies(self.project_root)
        except SourceError:
            config = {}
        invader = self.project_root / ".private/deps/invader"
        config.setdefault("definitions_root", invader / "src/tag/hek/definition")
        config.setdefault("layout_manifest", self.project_root / "installer/layout-manifest.json")
        config.setdefault("palette", invader / "src/bitmap/p8/p8_palette")
        config.setdefault("decoder_receipt", self.project_root / ".private/toolchain/audio-decoder-tools.json")
        config.setdefault("saturn_toolchain", self.project_root / ".private/deps/joengine")

        dialog = tk.Toplevel(self.winfo_toplevel(), background=COLORS["space"])
        dialog.title("Build setup")
        dialog.transient(self.winfo_toplevel())
        panel = ttk.Frame(dialog, padding=22)
        panel.pack(fill="both", expand=True)
        panel.columnconfigure(1, weight=1)
        ttk.Label(panel, text="Select the reviewed local converters and Saturn toolchain.",
                  style="Status.TLabel").grid(row=0, column=0, columnspan=3, sticky="w", pady=(0, 10))
        variables = {}
        paths = (
            ("layout_reader", "External layout reader (optional)", False),
            ("definitions_root", "Tag definitions", True),
            ("layout_manifest", "Tag-layout receipt", False),
            ("palette", "Source palette", False),
            ("decoder_receipt", "Audio decoder receipt", False),
            ("saturn_toolchain", "Saturn toolchain", True),
        )
        for row, (key, label, directory) in enumerate(paths, 1):
            value = variables[key] = tk.StringVar(dialog, value=config.get(key, ""))
            ttk.Label(panel, text=label).grid(row=row, column=0, sticky="w", padx=(0, 12), pady=4)
            ttk.Entry(panel, textvariable=value, width=52).grid(row=row, column=1, sticky="ew", pady=4)

            def browse(variable=value, choose_directory=directory, title=label):
                if choose_directory:
                    path = filedialog.askdirectory(parent=dialog, title=title, mustexist=True)
                else:
                    path = filedialog.askopenfilename(parent=dialog, title=title)
                if path:
                    variable.set(path)

            ttk.Button(panel, text="Browse…", command=browse).grid(row=row, column=2, padx=(10, 0), pady=4)

        def verify():
            selection = {key: value.get().strip() for key, value in variables.items()}
            if not all(selection[key] for key in SETUP_PATHS):
                hint.set("Choose each required build dependency.")
                return
            dialog.destroy()
            self.operation = "setup"
            self.message.set("Verifying build dependencies…")
            self.detail.set("Checking the selected files against the reviewed inputs.")
            for widget in self.source_controls + [self.check_button, self.setup_button, self.convert_button,
                                                  self.build_button]:
                widget.configure(state="disabled")
            self.worker = threading.Thread(target=self.setup_worker, args=(selection,), daemon=False)
            self.worker.start()

        hint = tk.StringVar(dialog)
        ttk.Label(panel, textvariable=hint, style="Muted.TLabel").grid(row=7, column=0, columnspan=2, sticky="w")
        ttk.Button(panel, text="Verify and save", style="Primary.TButton",
                   command=verify).grid(row=8, column=2, sticky="e", pady=(12, 0))
        ttk.Button(panel, text="Cancel", command=dialog.destroy).grid(row=8, column=1, sticky="e", pady=(12, 0))
        dialog.bind("<Escape>", lambda _: dialog.destroy())
        dialog.grab_set()

    def setup_worker(self, selection):
        try:
            save_dependencies(self.project_root, selection)
            self.events.put(("setup-complete", None))
        except SourceError as error:
            self.events.put(("setup-error", str(error)))
        except (OSError, ValueError, KeyError, IndexError):
            self.events.put(("setup-error", "The selected build dependencies could not be verified."))

    def start_check(self):
        if self.worker and self.worker.is_alive():
            return
        selected = (self.xbox.get().strip(), self.pc.get().strip())
        xbox_path, pc_path = map(Path, selected)
        if not all(selected) or not pc_path.is_dir() or not (xbox_path.is_dir() or (xbox_path.is_file() and xbox_path.suffix.lower() == ".iso")):
            self.message.set("Choose an existing Xbox backup image or maps folder, and the PC maps folder.")
            return
        self.cancel_requested.clear()
        self.result = None
        self.prepared = None
        self.checked_selection = selected
        self.operation = "check"
        self.convert_button.configure(state="disabled")
        self.build_button.configure(state="disabled")
        for row in self.rows.get_children():
            self.rows.delete(row)
        self.progress["value"] = 0
        self.message.set("Checking game files…")
        self.detail.set("Reading headers and calculating hashes. You can cancel safely.")
        for widget in self.source_controls + [self.check_button, self.setup_button]:
            widget.configure(state="disabled")
        self.cancel_button.configure(state="normal")
        self.worker = threading.Thread(target=self.check_worker, args=selected, daemon=False)
        self.worker.start()

    def start_conversion(self):
        if self.worker and self.worker.is_alive():
            return
        if not self.result or not self.result.get("identification_complete"):
            self.message.set("Check the selected game files before preparing the maps.")
            return
        if (self.xbox.get().strip(), self.pc.get().strip()) != self.checked_selection:
            self.message.set("Check the updated game-file selection first.")
            return
        xbox_image = self.checked_selection[0] if self.result.get("extraction_manifest_sha256") else None
        self.operation = "prepare" if xbox_image else "convert"
        self.cancel_requested.clear()
        self.progress["maximum"] = 19
        self.progress["value"] = 0
        self.message.set("Preparing game assets…" if xbox_image else "Preparing Saturn maps…")
        self.detail.set("Reading the checked game files and preparing Saturn resources.")
        self.prepared = None
        for widget in self.source_controls + [self.check_button, self.setup_button, self.convert_button, self.build_button]:
            widget.configure(state="disabled")
        self.cancel_button.configure(state="normal")
        self.worker = threading.Thread(target=self.convert_worker, args=(self.result, xbox_image), daemon=False)
        self.worker.start()

    def convert_worker(self, catalogue, xbox_image=None):
        def progress(event):
            try:
                self.events.put_nowait(("progress", event))
            except queue.Full:
                pass
        try:
            from .game_data import prepare_game_data, prepare_saturn_maps
            dependencies = world_dependencies(self.project_root)
            extraction = None
            if catalogue.get("extraction_manifest_sha256"):
                first = next(row for row in catalogue["sources"] if row["key"] == "xbox:beavercreek")
                extraction = Path(first["path"]).parent / "EXTRACTION.json"
            stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S%fZ")
            options = dict(catalogue=catalogue, dependencies=dependencies, extraction_manifest=extraction,
                           cancel=self.cancel_requested.is_set, progress=progress)
            if xbox_image:
                tools = decoder_tools(self.project_root, dependencies)
                output = self.project_root / ".private/installer/game-builds" / stamp
                result = prepare_game_data(**options, output=output, xbox_image=xbox_image, decoder_tools=tools)
                receipt = hashlib.sha256((output / "GAME_DATA.json").read_bytes()).hexdigest()
                self.events.put(("assets-prepared", (result, output, receipt)))
            else:
                output = self.project_root / ".private/installer/source-builds" / stamp
                result = prepare_saturn_maps(**options, output=output)
                self.events.put(("converted", result))
        except Cancelled:
            self.events.put(("cancelled", None))
        except SourceError as error:
            self.events.put(("error", error.code + ": " + str(error)))
        except Exception:
            self.events.put(("error", "Saturn asset preparation could not finish."))

    def start_build(self):
        if self.worker and self.worker.is_alive():
            return
        if not self.prepared or (self.xbox.get().strip(), self.pc.get().strip()) != self.checked_selection:
            self.message.set("Check the game files and prepare the selected assets first.")
            return
        self.cancel_requested.clear()
        self.operation = "build"
        self.message.set("Building the Saturn playtest…")
        self.detail.set("Assembling the combined image from the prepared local game data.")
        for widget in self.source_controls + [self.check_button, self.setup_button, self.convert_button, self.build_button]:
            widget.configure(state="disabled")
        self.cancel_button.configure(state="normal")
        self.worker = threading.Thread(target=self.build_worker, args=self.prepared, daemon=False)
        self.worker.start()

    def build_worker(self, assets, receipt):
        try:
            from .build_disc import build_combined_playtest
            stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S%fZ")
            output = self.project_root / ".private/installer/discs" / stamp
            result = build_combined_playtest(assets=assets, expected=receipt, output=output,
                                             cancel=self.cancel_requested.is_set)
            self.events.put(("disc-built", result))
        except Cancelled:
            self.events.put(("cancelled", None))
        except SourceError as error:
            self.events.put(("error", error.code + ": " + str(error)))
        except Exception:
            self.events.put(("error", "The Saturn playtest image could not be built."))

    def check_worker(self, xbox, pc):
        def progress(event):
            try:
                self.events.put_nowait(("progress", event))
            except queue.Full:
                pass
        try:
            stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S%fZ")
            output = self.project_root / ".private/installer/runs" / stamp
            result = check_game_files(xbox_input=xbox, pc_maps=pc, output=output,
                                      cancel=self.cancel_requested.is_set, progress=progress)
            self.events.put(("complete", result))
        except Cancelled:
            self.events.put(("cancelled", None))
        except SourceError as error:
            self.events.put(("error", error.code + ": " + str(error)))
        except Exception:
            self.events.put(("error", "The check could not finish. No game build was accepted."))

    def cancel(self):
        self.cancel_requested.set()
        self.cancel_button.configure(state="disabled")
        self.message.set("Cancelling safely…")

    def drain(self):
        while True:
            try:
                kind, value = self.events.get_nowait()
            except queue.Empty:
                break
            if kind == "progress":
                if value.get("stage") == "cook-maps":
                    self.message.set("Building Saturn map banks…")
                if value.get("stage") == "cook-gameplay":
                    self.message.set("Reading original gameplay data…")
                if value.get("stage") == "cook-render":
                    self.message.set("Preparing world textures…")
                if value.get("stage") == "cook-match-audio":
                    self.message.set("Preparing original weapon sounds…")
                if value.get("stage") == "gameplay-sprites":
                    self.message.set("Preparing original first-person weapon sprites…")
                if value.get("stage") == "gameplay-effects":
                    self.message.set("Preparing original grenade effect sprites…")
                if value.get("stage") == "gameplay-weapon-effects":
                    self.message.set("Preparing original muzzle flashes and projectile trails…")
                if value.get("stage") == "gameplay-muzzle":
                    self.message.set("Preparing original first-person muzzle flashes…")
                if value.get("stage") == "actor-color-sprites":
                    self.message.set("Preparing character sprites for profile colors…")
                if value.get("stage") == "cook-ctf-flags":
                    self.message.set("Preparing original Capture the Flag banners…")
                if value.get("stage") == "gameplay-reticles":
                    self.message.set("Preparing original weapon reticles…")
                if value.get("stage") == "gameplay-ammo-hud":
                    self.message.set("Preparing original ammo counters…")
                if value.get("stage") == "gameplay-rifle-display":
                    self.message.set("Preparing the original rifle display…")
                if value.get("stage") == "gameplay-player-hud":
                    self.message.set("Preparing original player HUD elements…")
                if value.get("stage") == "cook-menu":
                    self.message.set("Preparing original menu artwork and audio…")
                if "maps_done" in value:
                    self.progress["maximum"] = value.get("maps_total", 19)
                    self.progress["value"] = value["maps_done"]
                if value.get("stage") == "hash-disc":
                    total = max(value.get("bytes_total", 1), 1)
                    self.progress["maximum"] = 100
                    self.progress["value"] = value.get("bytes_done", 0) * 100 / total
                    self.detail.set("Reading the original Xbox backup image…")
                if "files_done" in value:
                    self.progress["maximum"] = value.get("files_total", 24)
                    self.progress["value"] = value["files_done"]
                if "source" in value:
                    self.detail.set(("Checking " if self.operation == "check" else "Preparing ") + str(value["source"]))
            elif kind == "complete":
                self.result = value
                self.progress["value"] = value["required_file_count"]
                count = sum(row["status"] == "IDENTIFIED" for row in value["sources"] if row["required"])
                self.message.set(f"{count}/{value['required_file_count']} required files identified.")
                image_checked = bool(value.get("extraction_manifest_sha256"))
                self.convert_button.configure(text="Prepare game assets" if image_checked else "Prepare Saturn maps")
                self.detail.set("Source check complete. You can prepare the selected assets." if value["identification_complete"] else "Some files are missing or unsupported. Check the results below.")
                for item in value["sources"]:
                    self.rows.insert("", "end", values=(item["origin"], item["key"].split(":", 1)[1] + ".map",
                                                          item.get("message", item["status"])))
                self.finish()
            elif kind == "converted":
                self.progress["maximum"] = self.progress["value"] = value["map_count"]
                self.message.set(f"Saturn resource banks prepared for all {value['map_count']} maps.")
                self.detail.set(f"Prepared geometry, collision, textures, spawn records and climbable surfaces for {value['ladder_map_count']} maps with original ladders.")
                self.finish()
            elif kind == "assets-prepared":
                value, output, receipt = value
                self.prepared = (output, receipt)
                self.progress["maximum"] = self.progress["value"] = value["map_count"]
                self.message.set("Game assets prepared from the checked backups.")
                self.detail.set(f"All 19 map banks are prepared, with original ladder surfaces on {value['ladder_map_count']} maps. Menu audio, weapon audio and effect sprites are ready for runtime integration.")
                self.finish()
            elif kind == "disc-built":
                self.progress["maximum"] = self.progress["value"] = 1
                self.message.set(f"Combined Saturn playtest built with {value['map_count']} maps.")
                self.detail.set(f"Open scene.cue from {value['output']} in a Saturn emulator.")
                self.finish()
            elif kind in ("setup-complete", "setup-error"):
                self.message.set("Build setup saved." if kind == "setup-complete" else value)
                self.detail.set("You can now prepare game assets and build a playtest."
                                if kind == "setup-complete" else "Open Build setup to review the selected inputs.")
                self.finish()
            elif kind in ("cancelled", "error"):
                self.message.set(("Check" if self.operation == "check" else "Preparation") + " cancelled." if kind == "cancelled" else value)
                self.detail.set("No game build or installed output was accepted.")
                self.finish()
        if self.closing and (self.worker is None or not self.worker.is_alive()):
            self.winfo_toplevel().destroy()
            return
        self.after(50, self.drain)

    def finish(self):
        for widget in self.source_controls + [self.check_button, self.setup_button]:
            widget.configure(state="normal")
        self.cancel_button.configure(state="disabled")
        self.convert_button.configure(state="normal" if self.result and self.result.get("identification_complete") else "disabled")
        self.build_button.configure(state="normal" if self.prepared else "disabled")

    def close(self):
        if self.worker and self.worker.is_alive():
            self.closing = True
            if self.operation != "setup":
                self.cancel()
        else:
            self.winfo_toplevel().destroy()


def main():
    window = tk.Tk()
    window.title(INSTALLER_NAME + " Installer")
    window.geometry("1000x840")
    window.minsize(860, 740)
    InstallerWindow(window, Path(__file__).resolve().parents[1])
    window.mainloop()
    return 0
