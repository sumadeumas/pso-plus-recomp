#!/usr/bin/env python3
"""A window for building the PS4 and Windows versions: installs the programs, clones or updates the
project, and runs setup.py, build_ps4.py and build.py for you, showing their output.

  python pso_builder_gui.py

By CaptainTuckerRvB (https://github.com/CaptainTuckerRvB).
"""
import os
import re
import sys
import hashlib
import queue
import subprocess
import threading
import shutil
import tkinter as tk
from tkinter import ttk, filedialog, messagebox

REPO_URL = "https://github.com/sumadeumas/pso-plus-recomp.git"
# Inside a copy of the project, build that copy; on its own, clone into ./pso-plus-recomp
_HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_PROJECT_DIR = (_HERE if os.path.isfile(os.path.join(_HERE, "setup.py"))
                       else os.path.join(os.getcwd(), "pso-plus-recomp"))

# Run the project's scripts with the same Python that runs this GUI. A bare "python" can hit the
# Microsoft Store stub in WindowsApps, which isn't Python at all.
PYTHON = "python" if getattr(sys, "frozen", False) else sys.executable

# Child Python scripts write to a pipe here: make them flush every line and write UTF-8.
CHILD_ENV = dict(os.environ, PYTHONUNBUFFERED="1", PYTHONIOENCODING="utf-8")

# winget exit codes that mean "nothing to do": no newer version, or already installed
WINGET_NOTHING_TO_DO = (0x8A15002B, 0x8A150061)

# Expected byte sizes & output paths from documentation
EXPECTED_PIGLET_SIZE = 744208
EXPECTED_SHACC_SIZE = 10394272
# The same SHA-256 checksums setup.py checks (the 4.74 devkit builds RetroArch for PS4 ships)
SPRX_SHA256 = {
    "libScePigletv2VSH.sprx": "69d6b3adc85b6edf5208b7f18fad3b2638ae7c4648f78880877bae3aa4202efd",
    "libSceShaccVSH.sprx": "0a64982b0d7e33701745ab5180a1d314c11980215e418d14e868c75de3ca1e12",
}
PS4_PKG_REL_PATH = os.path.join("build", "ps4", "pkg", "IV0000-PSOR00001_00-PSORECOMP0000000.pkg")
WIN_EXE_REL_PATH = os.path.join("build", "host", "psorecomp.exe")
MIN_EXPECTED_PKG_BYTES = 500 * 1024 * 1024  # Sanity floor (~500 MB) for a bundled ~1.5 GB PKG
MIN_EXPECTED_EXE_BYTES = 256 * 1024        # Sanity floor (256 KB) for a compiled native executable


class PSOBuilderGUI(tk.Tk):
    def __init__(self):
        super().__init__()
        self.title("PSO Episode I & II Plus Recomp - Automated Builder")
        self.geometry("860x720")
        self.minsize(780, 650)
        self.configure(bg="#1e1e1e")

        self.is_running = False
        self.process = None
        # The worker thread never touches Tk itself: it queues callables that the main thread runs
        self._ui_queue = queue.Queue()
        self.after(50, self._drain_ui_queue)

        # Variables
        self.project_dir = tk.StringVar(value=DEFAULT_PROJECT_DIR)
        self.iso_path = tk.StringVar()
        self.modules_dir = tk.StringVar()
        self.build_target = tk.StringVar(value="PS4")  # PS4, Windows, Both
        self.status_text = tk.StringVar(value="Ready.")

        self._setup_styles()
        self._build_ui()
        self.after(200, self.check_environment)

    def _setup_styles(self):
        style = ttk.Style(self)
        style.theme_use("clam")

        bg_dark = "#1e1e1e"
        bg_panel = "#252526"
        fg_text = "#e0e0e0"
        accent = "#007acc"

        style.configure("TFrame", background=bg_dark)
        style.configure("Panel.TFrame", background=bg_panel, relief="groove", borderwidth=1)
        style.configure("TLabel", background=bg_dark, foreground=fg_text, font=("Segoe UI", 10))
        style.configure("Panel.TLabel", background=bg_panel, foreground=fg_text, font=("Segoe UI", 10))
        style.configure("Header.TLabel", background=bg_dark, foreground="#ffffff", font=("Segoe UI", 13, "bold"))
        style.configure("SubHeader.TLabel", background=bg_panel, foreground="#4fc1ff", font=("Segoe UI", 10, "bold"))
        style.configure("TRadiobutton", background=bg_panel, foreground=fg_text, font=("Segoe UI", 10))
        style.configure("TButton", font=("Segoe UI", 9, "bold"), padding=5)
        style.configure("Accent.TButton", background=accent, foreground="#ffffff", font=("Segoe UI", 10, "bold"), padding=6)
        style.map("Accent.TButton", background=[("active", "#005f9e")])

    def _build_ui(self):
        main_frame = ttk.Frame(self, padding=12)
        main_frame.pack(fill=tk.BOTH, expand=True)

        # Header
        header_frame = ttk.Frame(main_frame)
        header_frame.pack(fill=tk.X, pady=(0, 10))
        ttk.Label(header_frame, text="PSO Episode I & II Plus — Automated Build Manager", style="Header.TLabel").pack(side=tk.LEFT)
        ttk.Button(header_frame, text="Re-check System Tools", command=self.check_environment).pack(side=tk.RIGHT)

        # --- SECTION 1: Prerequisites ---
        prereq_frame = ttk.Frame(main_frame, style="Panel.TFrame", padding=10)
        prereq_frame.pack(fill=tk.X, pady=(0, 10))
        ttk.Label(prereq_frame, text="1. System Prerequisites (winget)", style="SubHeader.TLabel").pack(anchor=tk.W, pady=(0, 6))

        tools_grid = ttk.Frame(prereq_frame, style="Panel.TFrame")
        tools_grid.pack(fill=tk.X)

        self.tool_labels = {}
        tools = [
            ("git", "Git", "Git.Git", None),
            ("python", "Python 3.12+", "Python.Python.3.12", None),
            ("7z", "7-Zip (PS4)", "7zip.7zip", None),
            ("dotnet", ".NET 8 Runtime (PS4)", "Microsoft.DotNet.Runtime.8", None),
            ("cl", "VS C++ Build Tools (Win)", "Microsoft.VisualStudio.2022.BuildTools",
             '--override "--quiet --wait --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended"')
        ]

        for idx, (cmd, label, winget_id, extra_args) in enumerate(tools):
            row = idx // 2
            col = (idx % 2) * 3
            ttk.Label(tools_grid, text=f"{label}:", style="Panel.TLabel").grid(row=row, column=col, sticky=tk.W, padx=(4, 6), pady=3)
            lbl = ttk.Label(tools_grid, text="Checking...", style="Panel.TLabel", width=14)
            lbl.grid(row=row, column=col + 1, sticky=tk.W, pady=3)
            self.tool_labels[cmd] = lbl

            btn = ttk.Button(
                tools_grid,
                text="Install",
                command=lambda w=winget_id, a=extra_args, l=label: self.install_winget(w, a, l)
            )
            btn.grid(row=row, column=col + 2, sticky=tk.W, padx=(4, 18), pady=3)

        # --- SECTION 2: Paths & Target ---
        config_frame = ttk.Frame(main_frame, style="Panel.TFrame", padding=10)
        config_frame.pack(fill=tk.X, pady=(0, 10))
        ttk.Label(config_frame, text="2. Project & Game Configuration", style="SubHeader.TLabel").grid(row=0, column=0, columnspan=3, sticky=tk.W, pady=(0, 6))

        # Target Platform
        ttk.Label(config_frame, text="Build Target:", style="Panel.TLabel").grid(row=1, column=0, sticky=tk.W, pady=4)
        radio_frame = ttk.Frame(config_frame, style="Panel.TFrame")
        radio_frame.grid(row=1, column=1, columnspan=2, sticky=tk.W, pady=4)
        for mode in ("PS4", "Windows", "Both"):
            ttk.Radiobutton(
                radio_frame,
                text=mode,
                variable=self.build_target,
                value=mode,
                command=self._toggle_modules_state
            ).pack(side=tk.LEFT, padx=(0, 15))

        # Project Folder
        ttk.Label(config_frame, text="Project Folder:", style="Panel.TLabel").grid(row=2, column=0, sticky=tk.W, pady=4)
        ttk.Entry(config_frame, textvariable=self.project_dir, width=62).grid(row=2, column=1, sticky=tk.EW, padx=6, pady=4)
        ttk.Button(config_frame, text="Browse...", command=self._browse_project_dir).grid(row=2, column=2, pady=4)

        # Game ISO
        ttk.Label(config_frame, text="PSO Plus ISO/GCM:", style="Panel.TLabel").grid(row=3, column=0, sticky=tk.W, pady=4)
        ttk.Entry(config_frame, textvariable=self.iso_path, width=62).grid(row=3, column=1, sticky=tk.EW, padx=6, pady=4)
        ttk.Button(config_frame, text="Browse...", command=self._browse_iso).grid(row=3, column=2, pady=4)

        # PS4 SPRX Folder
        ttk.Label(config_frame, text="PS4 .sprx Folder:", style="Panel.TLabel").grid(row=4, column=0, sticky=tk.W, pady=4)
        self.modules_entry = ttk.Entry(config_frame, textvariable=self.modules_dir, width=62)
        self.modules_entry.grid(row=4, column=1, sticky=tk.EW, padx=6, pady=4)
        self.modules_btn = ttk.Button(config_frame, text="Browse...", command=self._browse_modules)
        self.modules_btn.grid(row=4, column=2, pady=4)

        config_frame.columnconfigure(1, weight=1)

        # --- SECTION 3: Actions ---
        action_frame = ttk.Frame(main_frame, style="Panel.TFrame", padding=10)
        action_frame.pack(fill=tk.X, pady=(0, 10))
        ttk.Label(action_frame, text="3. Build & Maintenance Actions", style="SubHeader.TLabel").pack(anchor=tk.W, pady=(0, 6))

        btn_row1 = ttk.Frame(action_frame, style="Panel.TFrame")
        btn_row1.pack(fill=tk.X, pady=2)

        ttk.Button(btn_row1, text="Clone / Update Repo", command=self.clone_or_update_repo).pack(side=tk.LEFT, padx=(0, 8))
        ttk.Button(btn_row1, text="Run Setup Only", command=self.run_setup_only).pack(side=tk.LEFT, padx=(0, 8))
        ttk.Button(btn_row1, text="Build Only", command=self.run_build_only).pack(side=tk.LEFT, padx=(0, 8))
        ttk.Button(btn_row1, text="▶ RUN FULL AUTO-BUILD", style="Accent.TButton", command=self.run_full_pipeline).pack(side=tk.LEFT, padx=(12, 8))

        btn_row2 = ttk.Frame(action_frame, style="Panel.TFrame")
        btn_row2.pack(fill=tk.X, pady=(6, 0))
        ttk.Button(btn_row2, text="Check Outputs", command=self.verify_selected_outputs).pack(side=tk.LEFT, padx=(0, 8))
        ttk.Button(btn_row2, text="Generate PS4 Button Prompts & Rebuild", command=self.run_ps_buttons).pack(side=tk.LEFT, padx=(0, 8))
        ttk.Button(btn_row2, text="Open Output Folder", command=self.open_output_folder).pack(side=tk.LEFT, padx=(0, 8))
        ttk.Button(btn_row2, text="Stop Process", command=self.stop_process).pack(side=tk.RIGHT)

        # --- SECTION 4: Console Log ---
        log_frame = ttk.Frame(main_frame, style="Panel.TFrame", padding=8)
        log_frame.pack(fill=tk.BOTH, expand=True)

        log_header = ttk.Frame(log_frame, style="Panel.TFrame")
        log_header.pack(fill=tk.X, pady=(0, 4))
        ttk.Label(log_header, text="Console Output", style="SubHeader.TLabel").pack(side=tk.LEFT)
        ttk.Button(log_header, text="Clear Log", command=self.clear_log).pack(side=tk.RIGHT)

        self.log_text = tk.Text(
            log_frame,
            bg="#121212",
            fg="#d4d4d4",
            insertbackground="#ffffff",
            font=("Consolas", 9),
            wrap=tk.WORD,
            state=tk.DISABLED
        )
        scrollbar = ttk.Scrollbar(log_frame, command=self.log_text.yview)
        self.log_text.configure(yscrollcommand=scrollbar.set)
        scrollbar.pack(side=tk.RIGHT, fill=tk.Y)
        self.log_text.pack(side=tk.LEFT, fill=tk.BOTH, expand=True)

        # Tag colors for log output
        self.log_text.tag_config("info", foreground="#4fc1ff")
        self.log_text.tag_config("success", foreground="#4ec9b0")
        self.log_text.tag_config("error", foreground="#f44747")
        self.log_text.tag_config("warn", foreground="#cca700")

        # Status Bar
        status_bar = ttk.Label(self, textvariable=self.status_text, relief=tk.SUNKEN, anchor=tk.W, padding=(8, 3))
        status_bar.pack(side=tk.BOTTOM, fill=tk.X)

    # --- UI Helpers ---
    def _drain_ui_queue(self):
        try:
            while True:
                self._ui_queue.get_nowait()()
        except queue.Empty:
            pass
        self.after(50, self._drain_ui_queue)

    def log(self, message, tag=None):
        def _append():
            self.log_text.configure(state=tk.NORMAL)
            self.log_text.insert(tk.END, message + "\n", tag)
            self.log_text.see(tk.END)
            self.log_text.configure(state=tk.DISABLED)
        self._ui_queue.put(_append)

    def clear_log(self):
        self.log_text.configure(state=tk.NORMAL)
        self.log_text.delete("1.0", tk.END)
        self.log_text.configure(state=tk.DISABLED)

    def set_status(self, text):
        self._ui_queue.put(lambda: self.status_text.set(text))

    def _toggle_modules_state(self):
        state = tk.DISABLED if self.build_target.get() == "Windows" else tk.NORMAL
        self.modules_entry.configure(state=state)
        self.modules_btn.configure(state=state)

    def _browse_project_dir(self):
        folder = filedialog.askdirectory(title="Select Project Folder")
        if folder:
            self.project_dir.set(folder)

    def _browse_iso(self):
        file_path = filedialog.askopenfilename(
            title="Select PSO Episode I & II Plus USA Image (GPOE8P)",
            filetypes=[("GameCube Disc Images", "*.iso *.gcm *.ciso"), ("All Files", "*.*")]
        )
        if file_path:
            self.iso_path.set(file_path)

    def _browse_modules(self):
        folder = filedialog.askdirectory(title="Select Folder Containing libScePigletv2VSH.sprx & libSceShaccVSH.sprx")
        if folder:
            self.modules_dir.set(folder)
            self._validate_sprx_files(folder)

    # --- Output Verification ---
    def verify_ps4_pkg(self, proj=None):
        proj = proj or self.project_dir.get().strip()
        pkg_path = os.path.join(proj, PS4_PKG_REL_PATH)

        if not os.path.isfile(pkg_path):
            self.log(f"[PKG MISSING] Expected PS4 package not found at: {pkg_path}", "error")
            return False

        size_bytes = os.path.getsize(pkg_path)
        size_mb = size_bytes / (1024 ** 2)
        size_gb = size_bytes / (1024 ** 3)

        self.log(
            f"[PKG FOUND] {pkg_path}\n"
            f"            Size: {size_bytes:,} bytes ({size_mb:.1f} MB / {size_gb:.2f} GB)",
            "success" if size_bytes >= MIN_EXPECTED_PKG_BYTES else "warn"
        )

        if size_bytes < MIN_EXPECTED_PKG_BYTES:
            self.log(
                "[PKG WARNING] File size is smaller than expected (~1.5 GB). Verify the build log and game/module inputs.",
                "warn"
            )
        return True

    def verify_win_exe(self, proj=None):
        proj = proj or self.project_dir.get().strip()
        exe_path = os.path.join(proj, WIN_EXE_REL_PATH)

        if not os.path.isfile(exe_path):
            self.log(f"[EXE MISSING] Expected Windows executable not found at: {exe_path}", "error")
            return False

        size_bytes = os.path.getsize(exe_path)
        size_mb = size_bytes / (1024 ** 2)
        size_kb = size_bytes / 1024

        self.log(
            f"[EXE FOUND] {exe_path}\n"
            f"            Size: {size_bytes:,} bytes ({size_kb:.1f} KB / {size_mb:.2f} MB)",
            "success" if size_bytes >= MIN_EXPECTED_EXE_BYTES else "warn"
        )

        if size_bytes < MIN_EXPECTED_EXE_BYTES:
            self.log(
                "[EXE WARNING] Executable size is unusually small. Check build.py output for warnings or errors.",
                "warn"
            )
        return True

    def verify_selected_outputs(self):
        target = self.build_target.get()
        self.log(f"\n>>> Checking Build Outputs ({target})", "info")
        results = []
        if target in ("PS4", "Both"):
            results.append(self.verify_ps4_pkg())
        if target in ("Windows", "Both"):
            results.append(self.verify_win_exe())
        return all(results) if results else False

    # --- Validation & Environment Checks ---
    def check_environment(self):
        self.log("=== Checking System Tools ===", "info")
        checks = {
            "git": shutil.which("git") is not None,
            "python": sys.version_info >= (3, 8) and os.path.isfile(PYTHON) if PYTHON != "python" else shutil.which("python") is not None,
            "7z": shutil.which("7z") is not None or os.path.exists(r"C:\Program Files\7-Zip\7z.exe")
                  or os.path.exists(r"C:\Program Files (x86)\7-Zip\7z.exe"),
            "dotnet": self._check_dotnet_runtime(),
            "cl": self._check_vs_build_tools()
        }

        for key, found in checks.items():
            lbl = self.tool_labels[key]
            if found:
                lbl.configure(text="✔ Installed", foreground="#4ec9b0")
            else:
                lbl.configure(text="✘ Missing", foreground="#f44747")

        target_drive = os.path.splitdrive(os.path.abspath(self.project_dir.get()))[0] or "C:"
        try:
            _, _, free = shutil.disk_usage(target_drive + "\\")
            free_gb = free / (1024 ** 3)
            if free_gb < 10:
                self.log(f"[WARNING] Only {free_gb:.1f} GB free on {target_drive}. At least 10 GB is recommended.", "warn")
            else:
                self.log(f"[OK] Disk space on {target_drive}: {free_gb:.1f} GB available.", "success")
        except Exception:
            pass

    def _check_dotnet_runtime(self):
        # setup.py needs a .NET runtime (for the package maker), not just the dotnet host
        if shutil.which("dotnet") is None:
            return False
        try:
            out = subprocess.run(["dotnet", "--list-runtimes"], capture_output=True, text=True,
                                 creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)).stdout
        except OSError:
            return False
        return "Microsoft.NETCore.App" in out

    def _check_vs_build_tools(self):
        # The same test build.py uses: vswhere finds the C++ tools and vcvars64.bat is there
        vswhere = os.path.join(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)"),
                               "Microsoft Visual Studio", "Installer", "vswhere.exe")
        if not os.path.exists(vswhere):
            return False
        try:
            out = subprocess.run(
                [
                    vswhere, "-latest", "-products", "*",
                    "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                    "-property", "installationPath"
                ],
                capture_output=True, text=True,
                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)
            ).stdout.strip()
        except OSError:
            return False
        if not out:
            return False
        return os.path.exists(os.path.join(out.splitlines()[0], "VC", "Auxiliary", "Build", "vcvars64.bat"))

    def _validate_sprx_files(self, folder):
        expected_sizes = {"libScePigletv2VSH.sprx": EXPECTED_PIGLET_SIZE, "libSceShaccVSH.sprx": EXPECTED_SHACC_SIZE}
        errors = []

        for name, digest in SPRX_SHA256.items():
            path = os.path.join(folder, name)
            if not os.path.isfile(path):
                errors.append(f"Missing {name}")
                continue
            sz = os.path.getsize(path)
            if sz != expected_sizes[name]:
                errors.append(f"{name} size mismatch ({sz:,} bytes; expected {expected_sizes[name]:,} bytes from 4.74 dev firmware).")
                continue
            h = hashlib.sha256()
            with open(path, "rb") as f:
                for chunk in iter(lambda: f.read(1 << 20), b""):
                    h.update(chunk)
            if h.hexdigest() != digest:
                errors.append(f"{name} has the right size but the wrong checksum: it isn't the 4.74 dev-firmware build.")

        if errors:
            for e in errors:
                self.log(f"[SPRX ERROR] {e}", "error")
            return False

        self.log("[OK] Both 4.74 dev-firmware .sprx modules verified by checksum.", "success")
        return True

    def _validate_inputs(self, require_iso=True):
        target = self.build_target.get()

        if require_iso:
            iso = self.iso_path.get().strip()
            if not iso or not os.path.isfile(iso):
                messagebox.showerror("Missing Game Image", "Please select a valid PSO Episode I & II Plus USA (.iso, .gcm, or .ciso) file.")
                return False

        if target in ("PS4", "Both"):
            mod_dir = self.modules_dir.get().strip()
            if not mod_dir or not os.path.isdir(mod_dir):
                messagebox.showerror("Missing PS4 Modules", "Please select the folder containing libScePigletv2VSH.sprx and libSceShaccVSH.sprx.")
                return False
            if not self._validate_sprx_files(mod_dir):
                messagebox.showerror("Invalid PS4 Modules", "One or both .sprx files are missing or have the wrong byte size. Check the log for details.")
                return False

        return True

    # --- Process Execution Engine ---
    def _run_sequence(self, commands, verify_pkg_after=False, verify_exe_after=False):
        if self.is_running:
            messagebox.showwarning("Busy", "A task is already running. Please wait or click Stop Process.")
            return

        proj = self.project_dir.get().strip()  # read Tk variables here, on the main thread

        def worker():
            self.is_running = True
            self.set_status("Running...")
            try:
                for desc, cmd, cwd in commands:
                    if not self.is_running:
                        self.log("Process cancelled by user.", "warn")
                        break

                    attempts = 0

                    while attempts < 2:
                        attempts += 1
                        dubious_path = None

                        self.log(f"\n>>> {desc}", "info")
                        self.log(f"Command: {' '.join(cmd) if isinstance(cmd, list) else cmd}", "info")

                        if cwd and not os.path.exists(cwd):
                            os.makedirs(cwd, exist_ok=True)

                        self.process = subprocess.Popen(
                            cmd,
                            cwd=cwd,
                            stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT,
                            stdin=subprocess.DEVNULL,
                            text=True,
                            encoding="utf-8",
                            errors="replace",
                            bufsize=1,
                            env=CHILD_ENV,
                            shell=isinstance(cmd, str),
                            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)
                        )

                        for line in self.process.stdout:
                            clean = line.rstrip()
                            if clean:
                                match = re.search(r"detected dubious ownership in repository at '(.+?)'", clean)
                                if match:
                                    dubious_path = match.group(1)
                                tag = "error" if ("error" in clean.lower() or "failed" in clean.lower()) else None
                                self.log(clean, tag)

                        self.process.wait()

                        if not self.is_running:
                            self.log("[STOPPED] Cancelled by user.", "warn")
                            self.set_status("Stopped.")
                            return

                        if (self.process.returncode & 0xFFFFFFFF) in WINGET_NOTHING_TO_DO:
                            self.log("[INFO] winget says it's already installed and up to date. Re-checking tools...", "warn")
                            self._ui_queue.put(self.check_environment)
                            break

                        if dubious_path and attempts < 2:
                            self.log(f"[AUTO-FIX] Adding Git safe.directory for '{dubious_path}' and retrying...", "warn")
                            subprocess.run(
                                ["git", "config", "--global", "--add", "safe.directory", dubious_path],
                                check=False
                            )
                            continue

                        if self.process.returncode != 0:
                            self.log(f"[FAILED] Step exited with code {self.process.returncode}. Fix the issue above and re-run.", "error")
                            self.set_status("Failed — see log.")
                            return

                        self.log(f"[SUCCESS] Completed: {desc}", "success")
                        break

                if (verify_pkg_after or verify_exe_after) and self.is_running:
                    self.log("\n>>> Verifying Build Outputs", "info")
                    all_ok = True
                    if verify_pkg_after:
                        all_ok = self.verify_ps4_pkg(proj) and all_ok
                    if verify_exe_after:
                        all_ok = self.verify_win_exe(proj) and all_ok
                    if not all_ok:
                        self.set_status("Build finished, but one or more outputs were missing.")
                        return

                self.set_status("All tasks completed successfully.")
            except Exception as ex:
                self.log(f"[EXCEPTION] {ex}", "error")
                self.set_status("Error encountered.")
            finally:
                self.is_running = False
                self.process = None

        threading.Thread(target=worker, daemon=True).start()

    def stop_process(self):
        if self.is_running and self.process:
            self.is_running = False
            self.log("Terminating active process...", "warn")
            # Kill the whole tree: the build scripts run compilers as child processes, and winget runs
            # under cmd.exe, so terminating only the direct child would leave them running.
            subprocess.run(["taskkill", "/T", "/F", "/PID", str(self.process.pid)],
                           capture_output=True, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))

    # --- Button Actions ---
    def install_winget(self, package_id, extra_args, label):
        cmd = f"winget install --id {package_id} --accept-package-agreements --accept-source-agreements"
        if extra_args:
            cmd += f" {extra_args}"
        self.log(f"Note: After installing {label}, restart this GUI so updated PATH variables take effect.", "warn")
        self._run_sequence([(f"Installing {label} via winget", cmd, None)])

    def clone_or_update_repo(self):
        proj = self.project_dir.get().strip()
        if os.path.exists(os.path.join(proj, ".git")):
            self._run_sequence([("Updating pso-plus-recomp repository", ["git", "pull"], proj)])
        else:
            parent = os.path.dirname(os.path.abspath(proj))
            folder_name = os.path.basename(os.path.abspath(proj))
            self._run_sequence([("Cloning pso-plus-recomp repository", ["git", "clone", REPO_URL, folder_name], parent)])

    def _get_setup_commands(self):
        proj = self.project_dir.get().strip()
        iso = self.iso_path.get().strip()
        mod_dir = self.modules_dir.get().strip()
        target = self.build_target.get()
        cmds = []

        if target in ("PS4", "Both"):
            cmds.append((
                "Running setup.py for PS4",
                [PYTHON, "setup.py", "--disc", iso, "--modules", mod_dir],
                proj
            ))
        if target in ("Windows", "Both"):
            cmds.append((
                "Running setup.py for Windows",
                [PYTHON, "setup.py", "--disc", iso, "--windows"],
                proj
            ))
        return cmds

    def _get_build_commands(self):
        proj = self.project_dir.get().strip()
        target = self.build_target.get()
        cmds = []

        if target in ("PS4", "Both"):
            cmds.append(("Building PS4 Package (build_ps4.py)", [PYTHON, "build_ps4.py"], proj))
        if target in ("Windows", "Both"):
            cmds.append(("Building Windows Executable (build.py)", [PYTHON, "build.py"], proj))
        return cmds

    def run_setup_only(self):
        if not self._validate_inputs(require_iso=True):
            return
        self._run_sequence(self._get_setup_commands())

    def run_build_only(self):
        proj = self.project_dir.get().strip()
        if not os.path.exists(proj):
            messagebox.showerror("Missing Project", "Project folder does not exist yet. Clone the repo first.")
            return
        target = self.build_target.get()
        verify_pkg = target in ("PS4", "Both")
        verify_exe = target in ("Windows", "Both")
        self._run_sequence(self._get_build_commands(), verify_pkg_after=verify_pkg, verify_exe_after=verify_exe)

    def run_full_pipeline(self):
        if not self._validate_inputs(require_iso=True):
            return

        proj = self.project_dir.get().strip()
        cmds = []

        if os.path.exists(os.path.join(proj, ".git")):
            cmds.append(("Updating repository (git pull)", ["git", "pull"], proj))
        else:
            parent = os.path.dirname(os.path.abspath(proj))
            folder_name = os.path.basename(os.path.abspath(proj))
            cmds.append(("Cloning repository (git clone)", ["git", "clone", REPO_URL, folder_name], parent))

        cmds.extend(self._get_setup_commands())
        cmds.extend(self._get_build_commands())

        target = self.build_target.get()
        verify_pkg = target in ("PS4", "Both")
        verify_exe = target in ("Windows", "Both")
        self._run_sequence(cmds, verify_pkg_after=verify_pkg, verify_exe_after=verify_exe)

    def run_ps_buttons(self):
        proj = self.project_dir.get().strip()
        dump_dir = os.path.join(proj, "textures", "dump")
        required_tgas = ["CBE29DD1.tga", "D66C0884.tga", "CA75E765.tga", "3439219D.tga"]

        missing = [f for f in required_tgas if not os.path.isfile(os.path.join(dump_dir, f))]
        if missing:
            messagebox.showerror(
                "Missing Dumped Textures",
                f"The following files were not found in {dump_dir}:\n\n" + "\n".join(missing) +
                "\n\nDump them on PS4 using texdump=1 in /data/psorecomp/psorecomp.cfg first."
            )
            return

        cmds = [
            ("Installing Python image dependencies (numpy, scipy, pillow)", [PYTHON, "-m", "pip", "install", "numpy", "scipy", "pillow"], proj),
            ("Generating PlayStation button textures", [PYTHON, os.path.join("tools", "make_ps_buttons.py")], proj),
            ("Rebuilding PS4 PKG with PlayStation button prompts", [PYTHON, "build_ps4.py"], proj)
        ]
        self._run_sequence(cmds, verify_pkg_after=True)

    def open_output_folder(self):
        proj = self.project_dir.get().strip()
        pkg_dir = os.path.join(proj, "build", "ps4", "pkg")
        win_dir = os.path.join(proj, "build", "host")

        if os.path.exists(win_dir) and self.build_target.get() == "Windows":
            os.startfile(win_dir)
        elif os.path.exists(pkg_dir):
            os.startfile(pkg_dir)
        elif os.path.exists(win_dir):
            os.startfile(win_dir)
        elif os.path.exists(proj):
            os.startfile(proj)
        else:
            messagebox.showinfo("Not Found", "Build output folder does not exist yet.")


if __name__ == "__main__":
    app = PSOBuilderGUI()
    app.mainloop()