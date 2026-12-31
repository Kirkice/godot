"""Embedded by the editor. Run with python3 -I -c SOURCE PROJECT_ROOT ACTION [API_FINGERPRINT]."""

import json
import os
import queue
import re
import signal
import stat
import subprocess
import sys
import threading
import time
from pathlib import Path

SANDBOX = Path("/usr/bin/sandbox-exec")
USE_SANDBOX = sys.platform == "darwin" and SANDBOX.exists()
TIMEOUT = 480
MAX_OUTPUT = 32768
MAX_DIAGNOSTICS = 100

# Keep the profile static. Paths supplied by the editor may contain Scheme syntax.
PROFILE = """
(version 1)
(allow default)
(deny file-write*)
(allow file-write* (subpath (param "WORK")) (literal "/dev/null"))
(deny file-read*
    (subpath (string-append (param "HOME") "/.ssh"))
    (subpath (string-append (param "HOME") "/.aws"))
    (subpath (string-append (param "HOME") "/.gnupg"))
    (subpath (string-append (param "HOME") "/.kube"))
    (subpath (string-append (param "HOME") "/.config"))
    (subpath (string-append (param "HOME") "/Library/Keychains"))
    (subpath (string-append (param "HOME") "/Library/Application Support"))
    (literal (string-append (param "HOME") "/.netrc"))
    (literal (string-append (param "HOME") "/.git-credentials"))
    (literal (string-append (param "HOME") "/.cargo/credentials"))
    (literal (string-append (param "HOME") "/.cargo/credentials.toml"))
    (literal (string-append (param "CACHE") "/credentials"))
    (literal (string-append (param "CACHE") "/credentials.toml")))
"""
# Cargo updates its usage database and locks even in offline mode. Never grant
# write access to an external Cargo home's bin, configuration or credentials.
EXTERNAL_CACHE = """
(allow file-write*
    (subpath (string-append (param "CACHE") "/registry"))
    (subpath (string-append (param "CACHE") "/git"))
    (literal (string-append (param "CACHE") "/.package-cache"))
    (literal (string-append (param "CACHE") "/.package-cache-mutate"))
    (literal (string-append (param "CACHE") "/.global-cache"))
    (literal (string-append (param "CACHE") "/.global-cache-journal"))
    (literal (string-append (param "CACHE") "/.global-cache-wal"))
    (literal (string-append (param "CACHE") "/.global-cache-shm")))
"""


class CargoError(Exception):
    pass


def watch_editor(disconnected):
    # The editor holds the write end of stdin for the duration of the request.
    try:
        while os.read(0, 1):
            pass
    except OSError:
        pass  # Broken pipe on Windows.
    disconnected.set()


def windows_job():
    # Put this helper in the job before spawning anything, so even grandchildren
    # are killed by the OS on helper exit. The handle is intentionally process-lived.
    import ctypes
    from ctypes import wintypes

    class Limits(ctypes.Structure):
        _fields_ = [
            ("process_time", ctypes.c_int64),
            ("job_time", ctypes.c_int64),
            ("flags", wintypes.DWORD),
            ("min_working_set", ctypes.c_size_t),
            ("max_working_set", ctypes.c_size_t),
            ("active_processes", wintypes.DWORD),
            ("affinity", ctypes.c_size_t),
            ("priority", wintypes.DWORD),
            ("scheduling", wintypes.DWORD),
            ("io_counters", ctypes.c_uint64 * 6),
            ("memory_limits", ctypes.c_size_t * 4),
        ]

    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.CreateJobObjectW.restype = wintypes.HANDLE
    job = wintypes.HANDLE(kernel.CreateJobObjectW(None, None))
    limits = Limits(flags=0x2000)  # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
    if not job or not kernel.SetInformationJobObject(job, 9, ctypes.byref(limits), ctypes.sizeof(limits)):
        raise ctypes.WinError(ctypes.get_last_error())
    if not kernel.AssignProcessToJobObject(job, wintypes.HANDLE(-1)):
        raise ctypes.WinError(ctypes.get_last_error())


def read_lines(stream, messages, stdout):
    # Separate stderr from Cargo's JSON; interleaving breaks long diagnostics.
    with stream:
        for line in iter(lambda: stream.readline(512 * 1024), b""):
            messages.put((stdout, line.decode("utf-8", "replace")))
    messages.put(None)


def environment(root, work, home):
    # Use an allowlist, not a list of known token, wrapper and loader variables.
    env = {
        key: os.environ[key] for key in ("SystemRoot", "WINDIR", "USERPROFILE", "LOCALAPPDATA") if key in os.environ
    }
    dirs = []
    for key in ("RUSTUP_HOME", "CARGO_HOME"):
        path = Path(os.environ.get(key, ""))
        if path.is_absolute() and not path.resolve().is_relative_to(root):
            env[key] = str(path.resolve())
    paths = os.environ.get("PATH", "").split(os.pathsep)
    paths.extend((Path(env.get("CARGO_HOME", home / ".cargo")) / "bin", home / ".cargo/bin"))
    paths.extend(os.defpath.split(os.pathsep))
    for entry in paths:
        path = Path(entry)
        if path.is_absolute() and path.is_dir():
            path = path.resolve()
            if os.pathsep not in str(path) and not path.is_relative_to(root) and path not in dirs:
                dirs.append(path)
    env.update(
        PATH=os.pathsep.join(map(str, dirs)),
        HOME=str(home),
        RUSTUP_AUTO_INSTALL="0",
        RUSTC_WRAPPER="",
        RUSTC_WORKSPACE_WRAPPER="",
        CARGO_TERM_COLOR="never",
        CARGO_TARGET_DIR=str(work / "target"),
        TMPDIR=str(work / "tmp"),
        TEMP=str(work / "tmp"),
        TMP=str(work / "tmp"),
    )
    env.setdefault("CARGO_HOME", str(work / "cargo"))
    return env, dirs


class Runner:
    def __init__(self, result):
        self.result = result
        self.parent = os.getppid()
        self.deadline = time.monotonic() + TIMEOUT
        self.disconnected = threading.Event()
        self.interrupted = False
        for sig in (signal.SIGTERM, signal.SIGINT):
            signal.signal(sig, self.interrupt)
        if os.name == "nt":
            windows_job()
        if stat.S_ISFIFO(os.fstat(0).st_mode):
            threading.Thread(target=watch_editor, args=(self.disconnected,), daemon=True).start()

        root = Path(sys.argv[1])
        if not root.is_absolute() or not root.is_dir():
            raise CargoError("Expected an absolute project directory.")
        self.root = root.resolve()
        self.work = self.root / ".godot/rust"
        self.editor_tool = result["action"] == "editor-tool"
        self.library = f"godot_editor_task_{self.parent}" if self.editor_tool else "godot_game"
        self.crate = self.work / self.library if self.editor_tool else self.root / "rust"
        self.cwd = self.crate if self.crate.is_dir() else self.root
        home = Path.home().resolve()
        self.env, self.dirs = environment(self.root, self.work, home)
        cache = self.env["CARGO_HOME"]
        paths = [self.crate, self.work, self.work / "tmp", self.work / "target", self.crate / "Cargo.lock"]
        if Path(cache).is_relative_to(self.work):
            paths.append(Path(cache))
        for path in paths:
            if path.resolve() != path:
                raise CargoError(f"Rust project paths cannot contain symbolic links: {path}")
        (self.work / "tmp").mkdir(parents=True, exist_ok=True)
        self.sandbox = [str(SANDBOX), "-D", f"HOME={home}", "-D", f"WORK={self.work}", "-D", f"CACHE={cache}"]
        self.profile = PROFILE if Path(cache).is_relative_to(self.work) else PROFILE + EXTERNAL_CACHE
        self.artifact = None

    def interrupt(self, signum, frame):
        self.interrupted = True

    def log(self, text):
        self.result["output"] = (self.result["output"] + text[-MAX_OUTPUT:])[-MAX_OUTPUT:]

    def check_connection(self):
        if self.interrupted or self.disconnected.is_set() or os.getppid() != self.parent:
            raise CargoError("Rust operation cancelled: editor disconnected.")
        if time.monotonic() >= self.deadline:
            raise CargoError(f"Rust operation timed out after {TIMEOUT} seconds.")

    def run(self, args, fetch=False, probe=False):
        self.check_connection()
        self.result["exit_code"] = -1
        if USE_SANDBOX:
            profile = self.profile
            if fetch and not (self.crate / "Cargo.lock").exists():
                profile += '(allow file-write* (literal (param "LOCK")))\n'
            if not fetch:
                profile += "(deny network*)\n"
            args = self.sandbox + ["-D", f"LOCK={self.crate / 'Cargo.lock'}", "-p", profile, *args]
        messages = queue.Queue(maxsize=16)
        version = ""
        process = subprocess.Popen(
            args,
            cwd=self.cwd,
            env=self.env,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            start_new_session=os.name == "posix",
        )
        try:
            for stream in (process.stdout, process.stderr):
                threading.Thread(
                    target=read_lines, args=(stream, messages, stream is process.stdout), daemon=True
                ).start()
            remaining = 2
            while remaining:
                self.check_connection()
                try:
                    item = messages.get(timeout=0.1)
                except queue.Empty:
                    if os.name == "posix" and process.poll() is not None:
                        # A surviving child may still hold one of Cargo's pipes.
                        break
                    continue
                if item is None:
                    remaining -= 1
                    continue
                stdout, line = item
                if probe and stdout:
                    version = (version + line)[:8192]
                if stdout and not probe and not fetch and line.startswith("{") and self.cargo_message(line):
                    continue
                self.log(line)
            while process.poll() is None:
                self.check_connection()
                time.sleep(0.01)
            self.result["exit_code"] = process.returncode
        finally:
            if os.name == "posix":
                try:
                    os.killpg(process.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
            elif process.poll() is None:
                process.kill()
            process.wait()
        return version.strip()

    def select_installed_toolchain(self, cargo):
        # Only override an outdated rustup default, never a project's pinned toolchain.
        rustup = cargo.with_name("rustup.exe" if os.name == "nt" else "rustup")
        if not rustup.is_file() or rustup.resolve().is_relative_to(self.root):
            return False
        active = self.run([str(rustup), "show", "active-toolchain"], probe=True)
        if not active.endswith(" (default)"):
            return False
        host = active.split("-", 1)[-1].split()[0]
        installed = self.run([str(rustup), "toolchain", "list"], probe=True)
        candidates = {}
        for line in installed.splitlines():
            match = re.match(r"(\d+)\.(\d+)\.(\d+)-" + re.escape(host) + r"(?=\s|$)", line)
            if match and tuple(map(int, match.groups()[:2])) >= (1, 94):
                candidates[tuple(map(int, match.groups()))] = match[0]
        if not candidates:
            return False
        self.env["RUSTUP_TOOLCHAIN"] = candidates[max(candidates)]
        return True

    def toolchain(self, action):
        versions = {}
        self.result["toolchain"] = versions
        tools = ["cargo", "rustc"]
        if action in ("toolchain", "clippy"):
            tools.append("clippy-driver")
        for tool in tools:
            name = tool + (".exe" if os.name == "nt" else "")
            for directory in self.dirs:
                exe = directory / name
                if exe.is_file() and os.access(exe, os.X_OK) and not exe.resolve().is_relative_to(self.root):
                    break
            else:
                if tool == "clippy-driver" and action == "toolchain":
                    versions[tool] = ""
                    continue
                if tool == "clippy-driver":
                    raise CargoError("Missing Clippy. Run rustup component add clippy.")
                raise CargoError(f"Missing {tool}. Install Rust 1.94+ with rustup.")
            # Keep the proxy basename intact: rustup selects the tool by argv[0].
            version = self.run([str(exe), "--version"], probe=True)
            if self.result["exit_code"] != 0 or not version:
                missing = f"'{name}' is not installed" in self.result["output"]
                if tool == "clippy-driver" and action == "toolchain" and missing:
                    versions[tool] = ""
                    self.result["exit_code"] = 0
                    continue
                raise CargoError(f"Cannot run {tool} --version. Check the Rust installation and output.")
            versions[tool] = version
            if tool != "clippy-driver":
                match = re.match(rf"{tool} (\d+)\.(\d+)", version)
                if tool == "cargo" and match and tuple(map(int, match.groups())) < (1, 94) and self.select_installed_toolchain(exe):
                    version = self.run([str(exe), "--version"], probe=True)
                    versions[tool] = version
                    match = re.match(rf"{tool} (\d+)\.(\d+)", version)
                if not match or tuple(map(int, match.groups())) < (1, 94):
                    raise CargoError(f"Rust 1.94 or newer is required; found {version}.")
            if tool == "cargo":
                self.cargo = str(exe)
            elif tool == "rustc":
                self.env["RUSTC"] = str(exe)

    def resource_path(self, path):
        return "res://" + path.relative_to(self.root).as_posix()

    def cargo_message(self, line):
        try:
            data = json.loads(line)
        except (ValueError, RecursionError):
            return False  # Test output isn't necessarily JSON.
        reason = data.get("reason")
        if reason == "compiler-artifact":
            target = data["target"]
            if target["name"] == self.library and "cdylib" in target["crate_types"]:
                if Path(data["manifest_path"]) == self.crate / "Cargo.toml":
                    for filename in data["filenames"]:
                        path = Path(filename)
                        if path.suffix in (".dll", ".so", ".dylib"):
                            resolved = path.resolve()
                            if resolved.is_relative_to(self.work / "target"):
                                self.artifact = resolved
        elif reason == "compiler-message":
            msg = data["message"]
            self.log(msg.get("rendered") or msg["message"] + "\n")
            diagnostics = self.result["diagnostics"]
            if len(diagnostics) < MAX_DIAGNOSTICS:
                span = next((s for s in msg["spans"] if s["is_primary"]), {})
                filename = span.get("file_name", "")
                if filename:
                    path = (self.crate / filename).resolve()
                    if path.is_relative_to(self.root):
                        filename = self.resource_path(path)
                if self.editor_tool and filename == self.resource_path(self.crate / "src/task.rs"):
                    span["line_start"] = max(1, span["line_start"] - 1)
                    span["line_end"] = max(1, span["line_end"] - 1)
                diagnostics.append(
                    {
                        "code": (msg.get("code") or {}).get("code", "")[:100],
                        "level": msg["level"],
                        "message": msg["message"][:1024],
                        "file": filename[:1024],
                        "line": span.get("line_start", 0),
                        "column": span.get("column_start", 0),
                        "end_line": span.get("line_end", 0),
                        "end_column": span.get("column_end", 0),
                    }
                )
        elif reason not in ("build-script-executed", "build-finished"):
            return False
        return True

    def execute(self, action):
        self.toolchain(action)
        if action == "toolchain":
            return
        if not (self.crate / "Cargo.toml").is_file():
            raise CargoError("Missing res://rust/Cargo.toml. Create a Rust project first.")
        api = self.work
        if len(sys.argv) == 4:
            if not re.fullmatch("[0-9a-fA-F]{64}", sys.argv[3]):
                raise CargoError("Invalid Rust API fingerprint.")
            api /= sys.argv[3]
        for key, filename in (("API", "extension_api.json"), ("INTERFACE", "gdextension_interface.json")):
            path = api / filename
            if not path.is_file() or path.resolve() != path:
                raise CargoError(f"Missing or linked Godot API file: {path}")
            self.env[f"GDRUST_GODOT_{key}_JSON"] = str(path)

        # Fetch never compiles project sources. Only this step may create the
        # lockfile. Compilation and tests must use exactly those dependencies.
        fetch = [self.cargo, "fetch"]
        if (self.crate / "Cargo.lock").exists():
            fetch.append("--locked")
        self.run(fetch, fetch=True)
        if self.result["exit_code"] != 0:
            raise CargoError("Cargo fetch failed. Check network access, Cargo.lock and the dependency versions.")
        self.env["CARGO_NET_OFFLINE"] = "true"
        cargo_action = "build" if action in ("export-debug", "export-release", "editor-tool") else action
        command = [self.cargo, cargo_action, "--locked", "--offline", "--message-format=json"]
        if action == "export-release":
            command.extend(["--lib", "--release"])
        elif cargo_action == "build":
            command.append("--lib")
            if not self.editor_tool:
                # Keep native debugging for the game, not ephemeral snippets or engine bindings.
                command.extend(["--config", "profile.dev.package.godot_game.debug=2"])
        self.run(command)
        if self.result["exit_code"] != 0:
            raise CargoError(f"Cargo {action} failed. See diagnostics and output.")
        if cargo_action == "build":
            if not self.artifact or not self.artifact.is_file():
                raise CargoError(f"Cargo did not produce the {self.library} cdylib under .godot/rust/target.")
            self.result["artifact"] = self.resource_path(self.artifact)


def main():
    started = time.monotonic()
    action = sys.argv[2] if len(sys.argv) >= 3 else ""
    result = {
        "ok": False,
        "action": action,
        "diagnostics": [],
        "output": "",
        "exit_code": -1,
        "isolation": "macOS sandbox-exec; network allowed only for cargo fetch"
        if USE_SANDBOX
        else "No OS sandbox: build scripts and tests run with your permissions. Cargo builds offline.",
    }
    try:
        if len(sys.argv) not in (3, 4) or action not in (
            "toolchain", "check", "build", "test", "clippy", "export-debug", "export-release", "editor-tool"
        ):
            raise CargoError("Expected PROJECT_ROOT and a supported Rust action.")
        runner = Runner(result)
        runner.execute(action)
        runner.check_connection()
        result["ok"] = True
    except (CargoError, OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
        result["error"] = str(error)[:2048]
        result["output"] = (result["output"] + "\n" + result["error"])[-MAX_OUTPUT:]
    except (KeyError, TypeError, AttributeError) as error:
        result["error"] = f"Invalid Cargo JSON message: {error}"[:2048]
    result["elapsed_ms"] = int((time.monotonic() - started) * 1000)
    try:
        print(json.dumps(result, separators=(",", ":")), flush=True)
    except BrokenPipeError:
        os._exit(1)


if __name__ == "__main__":
    main()
