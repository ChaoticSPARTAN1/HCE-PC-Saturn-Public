"""Local source selection and cancellable identification window."""
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import queue
import threading
import tkinter as tk
from tkinter import filedialog, ttk

from .identify import check_game_files
from .cache_reader import Cancelled, SourceError, checked_path
from .dependencies import SETUP_PATHS, decoder_tools, find_blender, save_dependencies, world_dependencies
from .space_theme import COLORS, INSTALLER_NAME, SpaceHeader, apply_theme

SETUP_FIELDS = (
    ("layout_reader", "External layout reader (optional)", False),
    ("definitions_root", "Tag definitions", True),
    ("layout_manifest", "Tag-layout receipt", False),
    ("palette", "Source palette", False),
    ("decoder_receipt", "Audio decoder receipt", False),
    ("saturn_toolchain", "Saturn toolchain", True),
    ("blender", "Blender executable (optional)", False),
)

STAGE_MESSAGES = {
    "verify-executable": "Verifying original Xbox executable…",
    "cook-maps": "Building Saturn map banks…",
    "cook-render-data": "Preparing map textures and lighting…",
    "cook-render": "Preparing world textures…",
    "cook-gameplay": "Reading original gameplay data…",
    "gameplay-vehicles": "Reading original vehicle physics and driving data…",
    "vehicle-sprites": "Preparing original vehicle textures…",
    "vehicle-sites": "Checking original vehicle placements…",
    "cook-match-audio": "Preparing original weapon sounds…",
    "gameplay-multiplayer-audio": "Preparing original announcer and multiplayer audio…",
    "gameplay-sprites": "Preparing original first-person weapon sprites…",
    "gameplay-effects": "Preparing original grenade effect sprites…",
    "gameplay-weapon-effects": "Preparing original muzzle flashes and projectile trails…",
    "cook-proj-fx": "Preparing original projectile and tracer effects…",
    "cook-shield-fx": "Preparing original energy shield effects…",
    "cook-teleporter-fx": "Preparing original teleporter portal effects…",
    "cook-teleporter-receivers": "Checking one-way teleporter receiver positions…",
    "vehicle-blender-extract": "Extracting original 3D vehicle models…",
    "vehicle-blender-cook": "Cooking 3D hybrid vehicle hulls in Blender…",
    "vehicle-blender-blend": "Cooking 3D hybrid vehicle hulls in Blender…",
    "gameplay-muzzle": "Preparing original first-person muzzle flashes…",
    "gameplay-plasma-vent": "Preparing original plasma vent effects…",
    "actor-color-sprites": "Preparing character sprites for profile colors…",
    "cook-ctf-flags": "Preparing flags, skulls and animated hill boundaries…",
    "gameplay-reticles": "Preparing weapon and vehicle seat reticles…",
    "gameplay-ammo-hud": "Preparing original ammo counters…",
    "gameplay-weapon-icons": "Preparing original weapon HUD icons…",
    "gameplay-rifle-display": "Preparing the original rifle display…",
    "cook-menu": "Preparing original menu artwork and audio…",
    "cook-menu-map-card": "Preparing original map preview cards…",
    "gameplay-player-hud": "Preparing original player HUD elements…",
    "cook-skyboxes": "Preparing original 360-degree skyboxes…",
    "build-verify": "Verifying prepared game data…",
    "build-vehicles": "Verifying original vehicle assets…",
    "build-effects": "Verifying weapon effects and plasma banks…",
    "build-compile": "Compiling the combined 19-map Saturn disc…",
    "build-package": "Packaging and verifying the Saturn disc image…",
}

BUILD_STAGE_DETAILS = {
    "build-verify": "Checking prepared 19-map banks, audio, weapons and HUD.",
    "build-vehicles": "Checking vehicle sprites, map placements and driving sources.",
    "build-effects": "Checking muzzle flashes, projectile trails, impacts and plasma packs.",
    "build-compile": "Building the Saturn binary and staging all 19 maps and assets.",
    "build-package": "Checking final disc hashes against the verified build receipt.",
}


def _prepared_receipt(output, result, relief, source_mips=False, near32=False, terrain=False, priority=False,
                      filter_lightmaps=False):
    """Bind the build to the completed cook and the option selected before it started."""
    with checked_path(output / "GAME_DATA.json").open("rb") as stream:
        data = stream.read((1 << 20) + 1)
    if len(data) > 1 << 20:
        raise SourceError("CAPACITY", "The game asset receipt exceeds its size limit.")
    try:
        saved = json.loads(data)
    except ValueError as error:
        raise SourceError("INTEGRITY", "The game asset receipt is unreadable.") from error
    if not isinstance(saved, dict) or saved != result or not isinstance(saved.get("reports"), dict):
        raise SourceError("INTEGRITY", "The game asset receipt changed after preparation.")
    if (("relief/MANIFEST.json" in saved["reports"]) != bool(relief)
            or saved.get("baked_only", False) is not (relief == "baked")
            or saved.get("source_mips", False) is not source_mips
            or saved.get("near32", False) is not near32
            or saved.get("terrain_detail", False) is not terrain
            or saved.get("placement_priority", False) is not priority
            or saved.get("filter_lightmaps", False) is not filter_lightmaps
            or ((terrain or priority or filter_lightmaps) and not near32)):
        raise SourceError("INTEGRITY", "The prepared lighting differs from the selected option.")
    return hashlib.sha256(data).hexdigest()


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
        self.header.grid(row=0, column=0, sticky="ew", pady=(0, 10))
        sources = ttk.LabelFrame(self, text="Game files", padding=(14,6))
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
        self.relief = tk.StringVar(value="standard")
        self.source_mips = tk.BooleanVar(value=False)
        choices = ttk.Frame(sources)
        choices.grid(row=3, column=0, columnspan=4, sticky="w", pady=(8, 0))
        for label, mode in (("Standard", "standard"), ("Baked relief", "baked"),
                            ("Baked + live (4 MB)", "live"), ("Live + adaptive (4 MB)", "near32")):
            option = ttk.Radiobutton(choices, text=label, value=mode,
                                     variable=self.relief, command=self.texture_mode_changed)
            option.pack(side="left", padx=(0, 12))
            self.source_controls.append(option)
        textures = ttk.Frame(sources)
        textures.grid(row=4, column=0, columnspan=4, sticky="w", pady=(4, 0))
        mip = ttk.Checkbutton(textures, text="Use source mipmaps", variable=self.source_mips,
                              command=self.texture_mode_changed)
        mip.pack(side="left")
        self.source_controls.append(mip)
        self.terrain = tk.BooleanVar(value=False)
        blend = ttk.Checkbutton(textures, text="Blend source terrain detail (experimental, 4 MB)",
                                variable=self.terrain, command=self.terrain_changed)
        blend.pack(side="left", padx=(16, 0))
        self.source_controls.append(blend)
        self.priority = tk.BooleanVar(value=False)
        priority = ttk.Checkbutton(textures, text="Prioritize playable areas",
                                   variable=self.priority, command=self.priority_changed)
        priority.pack(side="left", padx=(12, 0))
        self.source_controls.append(priority)
        self.filter_lightmaps = tk.BooleanVar(value=False)
        light_filter = ttk.Checkbutton(textures, text="Filter lighting + color", variable=self.filter_lightmaps,
                                       command=self.lightmap_filter_changed)
        light_filter.pack(side="left", padx=(12, 0))
        self.source_controls.append(light_filter)
        actions = ttk.Frame(self)
        actions.grid(row=3, column=0, sticky="ew", pady=10)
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
        status.grid(row=4, column=0, sticky="ew", pady=(0, 8))
        status.columnconfigure(0, weight=1)
        ttk.Label(status, textvariable=self.message, wraplength=820, style="Status.TLabel").grid(row=0, column=0, sticky="w")
        self.progress = ttk.Progressbar(status, mode="determinate", maximum=24)
        self.progress.grid(row=1, column=0, sticky="ew", pady=5)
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
        ttk.Label(self, text="Use your Xbox image and PC maps for a full build. A maps folder alone prepares maps only.", wraplength=820, style="Muted.TLabel").grid(row=6, column=0, sticky="w", pady=(8, 4))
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
        if not config.get("blender"):
            detected_blender = find_blender()
            if detected_blender:
                config["blender"] = detected_blender

        dialog = tk.Toplevel(self.winfo_toplevel(), background=COLORS["space"])
        dialog.title("Build setup")
        dialog.transient(self.winfo_toplevel())
        panel = ttk.Frame(dialog, padding=22)
        panel.pack(fill="both", expand=True)
        panel.columnconfigure(1, weight=1)
        ttk.Label(panel, text="Select the reviewed local converters and Saturn toolchain.",
                  style="Status.TLabel").grid(row=0, column=0, columnspan=3, sticky="w", pady=(0, 10))
        variables = {}
        for row, (key, label, directory) in enumerate(SETUP_FIELDS, 1):
            value = variables[key] = tk.StringVar(dialog, value=config.get(key) or "")
            ttk.Label(panel, text=label).grid(row=row, column=0, sticky="w", padx=(0, 12), pady=4)
            ttk.Entry(panel, textvariable=value, width=52).grid(row=row, column=1, sticky="ew", pady=4)

            def browse(variable=value, choose_directory=directory, title=label, field_key=key):
                if choose_directory:
                    path = filedialog.askdirectory(parent=dialog, title=title, mustexist=True)
                elif field_key == "blender" and os.name == "nt":
                    path = filedialog.askopenfilename(
                        parent=dialog, title=title,
                        filetypes=(("Blender executable", "*.exe"), ("All files", "*.*")),
                    )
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
        hint_row = len(SETUP_FIELDS) + 1
        button_row = hint_row + 1
        ttk.Label(panel, textvariable=hint, style="Muted.TLabel").grid(row=hint_row, column=0, columnspan=2, sticky="w")
        ttk.Button(panel, text="Verify and save", style="Primary.TButton",
                   command=verify).grid(row=button_row, column=2, sticky="e", pady=(12, 0))
        ttk.Button(panel, text="Cancel", command=dialog.destroy).grid(row=button_row, column=1, sticky="e", pady=(12, 0))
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

    def lightmap_filter_changed(self):
        if self.filter_lightmaps.get():
            self.relief.set("near32")
        self.texture_mode_changed()

    def priority_changed(self):
        if self.priority.get():
            self.relief.set("near32")
        self.texture_mode_changed()

    def terrain_changed(self):
        if self.terrain.get():
            self.relief.set("near32")
        self.texture_mode_changed()

    def texture_mode_changed(self):
        if self.relief.get() == "near32":
            self.source_mips.set(True)
        else:
            self.terrain.set(False)
            self.priority.set(False)
            self.filter_lightmaps.set(False)
        self.relief_changed()

    def relief_changed(self):
        if self.prepared:
            self.prepared = None
            self.build_button.configure(state="disabled")
            self.message.set("Rendering option changed. Prepare game assets again to use this setting.")
            self.detail.set("Previously prepared files are unchanged.")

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
        lighting = {"standard": False, "live": True, "baked": "baked", "near32": True}[self.relief.get()]
        self.worker = threading.Thread(target=self.convert_worker,
                                       args=(self.result, xbox_image, lighting, self.source_mips.get(),
                                             self.relief.get() == "near32", self.terrain.get(), self.priority.get(),
                                             self.filter_lightmaps.get()), daemon=False)
        self.worker.start()

    def convert_worker(self, catalogue, xbox_image=None, relief=False, source_mips=False, near32=False, terrain=False, priority=False,
                       filter_lightmaps=False):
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
                result = prepare_game_data(**options, output=output, xbox_image=xbox_image, decoder_tools=tools,
                                           relief=relief, source_mips=source_mips, near32=near32, terrain=terrain,
                                           priority=priority, filter_lightmaps=filter_lightmaps)
                receipt = _prepared_receipt(output, result, relief, source_mips, near32, terrain, priority,
                                            filter_lightmaps)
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
        self.progress["maximum"] = 5
        self.progress["value"] = 0
        self.message.set("Building the combined 19-map Saturn playtest…")
        self.detail.set("Verifying prepared maps, weapons, effects and vehicles.")
        for widget in self.source_controls + [self.check_button, self.setup_button, self.convert_button, self.build_button]:
            widget.configure(state="disabled")
        self.cancel_button.configure(state="normal")
        self.worker = threading.Thread(target=self.build_worker, args=self.prepared, daemon=False)
        self.worker.start()

    def build_worker(self, assets, receipt):
        def progress(event):
            try:
                self.events.put_nowait(("progress", event))
            except queue.Full:
                pass
        try:
            from .build_disc import build_combined_playtest
            stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S%fZ")
            output = self.project_root / ".private/installer/discs" / stamp
            result = build_combined_playtest(assets=assets, expected=receipt, output=output,
                                             cancel=self.cancel_requested.is_set, progress=progress)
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
                stage = value.get("stage")
                if stage in STAGE_MESSAGES:
                    self.message.set(STAGE_MESSAGES[stage])
                if stage in BUILD_STAGE_DETAILS:
                    self.detail.set(BUILD_STAGE_DETAILS[stage])
                if "maps_done" in value:
                    self.progress["maximum"] = value.get("maps_total", 19)
                    self.progress["value"] = value["maps_done"]
                if "build_done" in value:
                    self.progress["maximum"] = value.get("build_total", 5)
                    self.progress["value"] = value["build_done"]
                if stage == "hash-disc":
                    total = max(value.get("bytes_total", 1), 1)
                    self.progress["maximum"] = 100
                    self.progress["value"] = value.get("bytes_done", 0) * 100 / total
                    self.detail.set("Reading the original Xbox backup image…")
                if "files_done" in value:
                    self.progress["maximum"] = value.get("files_total", 24)
                    self.progress["value"] = value["files_done"]
                if "source" in value:
                    self.detail.set(("Checking " if self.operation == "check" else "Preparing ") + str(value["source"]))
                elif "map" in value:
                    self.detail.set("Preparing " + str(value["map"]))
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
                lighting = "experimental lighting" if "relief/MANIFEST.json" in value["reports"] else "standard lighting"
                if value.get("baked_only"):
                    lighting = "baked relief"
                if value.get("source_mips"):
                    lighting += " and source mipmaps"
                if value.get("near32"):
                    lighting += " with 32×32 near textures and 64×64 source crops"
                if value.get("terrain_detail"):
                    lighting += " and source terrain detail"
                if value.get("placement_priority"):
                    lighting += " with playable areas prioritized"
                if value.get("filter_lightmaps"):
                    lighting += " and filtered lighting with base surface color"
                self.message.set(f"Game assets prepared from the checked backups with {lighting}.")
                self.detail.set(f"All 19 map banks are prepared, with original ladder surfaces on {value['ladder_map_count']} maps. Weapons, effects, vehicles, HUD and audio are ready to build.")
                self.finish()
            elif kind == "disc-built":
                self.progress["maximum"] = self.progress["value"] = 5
                self.message.set(f"Combined Saturn playtest built with {value['map_count']} maps.")
                features = value.get("features") or {}
                enabled = [label for key, label in (
                    ("relief", "experimental lighting"),
                    ("baked_only", "baked relief"),
                    ("source_mips", "source mipmaps"),
                    ("near32", "adaptive near textures"),
                    ("terrain_detail", "source terrain detail"),
                    ("placement_priority", "priority near placements"),
                    ("filter_lightmaps", "filtered lighting"),
                    ("all_weapons", "all 10 weapons"),
                    ("plasma", "plasma weapons"),
                    ("weapon_effects", "weapon effects"),
                    ("impact_effects", "impact effects"),
                    ("vehicles", "vehicles"),
                    ("vehicle_drive", "drivable vehicles"),
                    ("vehicle_hybrid", "3D vehicles"),
                    ("skyboxes", "skyboxes"),
                    ("teleporters", "teleporters"),
                    ("ctf_flags", "CTF and Oddball sprites for solo and split screen"),
                    ("hill_fx", "Animated King of the Hill boundaries"),
                ) if features.get(key)]
                summary = (" (" + ", ".join(enabled) + ")") if enabled else ""
                self.detail.set(f"Ready{summary}. Open scene.cue from {value['output']} in a Saturn emulator.")
                self.finish()
            elif kind in ("setup-complete", "setup-error"):
                self.message.set("Build setup saved." if kind == "setup-complete" else value)
                self.detail.set("You can now prepare game assets and build a playtest."
                                if kind == "setup-complete" else "Open Build setup to review the selected inputs.")
                self.finish()
            elif kind in ("cancelled", "error"):
                label = "Check" if self.operation == "check" else "Build" if self.operation == "build" else "Preparation"
                self.message.set(label + " cancelled." if kind == "cancelled" else value)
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
