#!/usr/bin/env python3
"""Build mic-tray with Clang and package into ./dist."""

from __future__ import annotations

import argparse
import io
import os
import shutil
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent
DIST = ROOT / "dist"
RES = ROOT / "res"
VERSION = "1.0.0"
APP = "mic-tray"


def run(cmd, *, cwd=None, env=None, check=True):
    print("+", " ".join(str(c) for c in cmd))
    return subprocess.run(cmd, cwd=cwd, env=env, check=check)


def which(name: str) -> str | None:
    return shutil.which(name)


def ensure_icons() -> Path:
    png = RES / "mic_on.png"
    ico = RES / "mic-tray.ico"
    if not png.exists():
        raise SystemExit(f"missing {png}")
    try:
        from PIL import Image

        im = Image.open(png).convert("RGBA")
        sizes = [(16, 16), (20, 20), (24, 24), (32, 32), (40, 40), (48, 48), (64, 64), (256, 256)]
        im.save(ico, format="ICO", sizes=sizes)
    except Exception:
        data = png.read_bytes()
        w = struct.unpack(">I", data[16:20])[0]
        h = struct.unpack(">I", data[20:24])[0]
        if w >= 256:
            w = 0
        if h >= 256:
            h = 0
        header = struct.pack("<HHH", 0, 1, 1)
        entry = struct.pack("<BBBBHHII", w, h, 0, 0, 1, 32, len(data), 22)
        ico.write_bytes(header + entry + data)
    print("icons:", ico)
    return ico


def vcvars_env() -> dict[str, str] | None:
    vswhere = Path(r"C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe")
    if not vswhere.exists():
        return None
    out = subprocess.check_output(
        [
            str(vswhere),
            "-latest",
            "-products",
            "*",
            "-requires",
            "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
            "-property",
            "installationPath",
        ],
        text=True,
    ).strip()
    if not out:
        return None
    bat = Path(out) / "VC" / "Auxiliary" / "Build" / "vcvars64.bat"
    if not bat.exists():
        return None
    dump = subprocess.check_output(f'call "{bat}" >nul 2>nul && set', shell=True, text=True, errors="replace")
    env = os.environ.copy()
    for line in dump.splitlines():
        if "=" in line and not line.startswith("="):
            k, _, v = line.partition("=")
            env[k] = v
    return env


def find_clang(windows: bool) -> tuple[str, str]:
    if windows:
        for name in ("clang-cl", "clang-cl.exe"):
            p = which(name)
            if p:
                return p, p
        llvm = Path(r"C:\Program Files\LLVM\bin")
        cl = llvm / "clang-cl.exe"
        if cl.exists():
            return str(cl), str(cl)
    cxx = which("clang++")
    cc = which("clang")
    if cxx and cc:
        return cc, cxx
    llvm = Path(r"C:\Program Files\LLVM\bin")
    if (llvm / "clang++.exe").exists():
        return str(llvm / "clang.exe"), str(llvm / "clang++.exe")
    raise SystemExit("Clang not found (clang-cl or clang++)")


def cmake_configure_build(build_dir: Path, cc: str, cxx: str, env: dict[str, str] | None, extra: list[str]):
    build_dir.mkdir(parents=True, exist_ok=True)
    env = env or os.environ.copy()
    ninja = shutil.which("ninja", path=env.get("PATH", os.environ.get("PATH", "")))
    gen = ["-G", "Ninja"] if ninja else []
    if ninja:
        extra = [f"-DCMAKE_MAKE_PROGRAM={ninja}", *extra]
    rc = shutil.which("rc", path=env.get("PATH", "")) or shutil.which("rc.exe", path=env.get("PATH", ""))
    mt = shutil.which("mt", path=env.get("PATH", "")) or shutil.which("mt.exe", path=env.get("PATH", ""))
    if rc:
        extra = [f"-DCMAKE_RC_COMPILER={rc}", *extra]
    if mt:
        extra = [f"-DCMAKE_MT={mt}", *extra]
    cmd = [
        "cmake",
        "-S",
        str(ROOT),
        "-B",
        str(build_dir),
        *gen,
        "-DCMAKE_BUILD_TYPE=Release",
        f"-DCMAKE_C_COMPILER={cc}",
        f"-DCMAKE_CXX_COMPILER={cxx}",
        *extra,
    ]
    run(cmd, env=env)
    run(["cmake", "--build", str(build_dir), "--config", "Release"], env=env)


def built_exe(build_dir: Path, windows: bool) -> Path:
    names = ["mic-tray.exe", "mic-tray"] if windows else ["mic-tray"]
    for n in names:
        p = build_dir / n
        if p.exists():
            return p
        p = build_dir / "Release" / n
        if p.exists():
            return p
    raise SystemExit(f"binary not found in {build_dir}")


def wsl_path(p: Path) -> str:
    s = str(p.resolve())
    if len(s) >= 2 and s[1] == ":":
        return "/mnt/" + s[0].lower() + s[2:].replace("\\", "/")
    return s.replace("\\", "/")


def write_iss(iss: Path, exe: Path, ico: Path):
    iss.write_text(
        f"""; Inno Setup — Mic Tray
#define AppVersion "{VERSION}"
[Setup]
AppId={{{{B5E8C2A1-4D3F-4A9B-8C1E-7F2A9D4B6C11}}}}
AppName=Mic Tray
AppVersion={{#AppVersion}}
AppPublisher=Mic Tray
DefaultDirName={{localappdata}}\\Programs\\Mic Tray
DefaultGroupName=Mic Tray
OutputDir={DIST.as_posix()}
OutputBaseFilename=mic-tray-{VERSION}-windows-x64-setup
SetupIconFile={ico.as_posix()}
Compression=lzma2
SolidCompression=yes
PrivilegesRequired=lowest
ArchitecturesAllowed=x64
ArchitecturesInstallIn64BitMode=x64
UninstallDisplayIcon={{app}}\\mic-tray.exe
WizardStyle=modern
[Tasks]
Name: autostart; Description: "Start with Windows"; Flags: unchecked
[Files]
Source: "{exe.as_posix()}"; DestDir: "{{app}}"; Flags: ignoreversion
[Icons]
Name: "{{group}}\\Mic Tray"; Filename: "{{app}}\\mic-tray.exe"
Name: "{{autostartup}}\\Mic Tray"; Filename: "{{app}}\\mic-tray.exe"; Tasks: autostart
[Run]
Filename: "{{app}}\\mic-tray.exe"; Description: "Launch Mic Tray"; Flags: nowait postinstall skipifsilent
""",
        encoding="utf-8",
    )


def write_nsi(nsi: Path, exe: Path, ico: Path):
    nsi.write_text(
        f"""!define APP "Mic Tray"
!define VER "{VERSION}"
OutFile "{DIST / f'mic-tray-{VERSION}-windows-x64-setup.exe'}"
InstallDir "$LOCALAPPDATA\\Programs\\Mic Tray"
RequestExecutionLevel user
Icon "{ico}"
SetCompressor /SOLID lzma
Page directory
Page instfiles
Section
  SetOutPath "$INSTDIR"
  File "{exe}"
  CreateShortcut "$SMPROGRAMS\\Mic Tray.lnk" "$INSTDIR\\mic-tray.exe"
  WriteUninstaller "$INSTDIR\\Uninstall.exe"
SectionEnd
Section "Uninstall"
  Delete "$INSTDIR\\mic-tray.exe"
  Delete "$INSTDIR\\Uninstall.exe"
  Delete "$SMPROGRAMS\\Mic Tray.lnk"
  RMDir "$INSTDIR"
SectionEnd
""",
        encoding="utf-8",
    )


def find_iscc() -> str | None:
    for p in (
        Path(os.environ.get("LOCALAPPDATA", "")) / "Programs" / "Inno Setup 6" / "ISCC.exe",
        Path(r"C:\Program Files (x86)\Inno Setup 6\ISCC.exe"),
        Path(r"C:\Program Files\Inno Setup 6\ISCC.exe"),
    ):
        if p.exists():
            return str(p)
    return which("iscc")


def find_makensis() -> str | None:
    for p in (Path(r"C:\Program Files (x86)\NSIS\makensis.exe"), Path(r"C:\Program Files\NSIS\makensis.exe")):
        if p.exists():
            return str(p)
    return which("makensis")


def package_iexpress(exe: Path) -> Path | None:
    iexpress = Path(os.environ.get("SystemRoot", r"C:\Windows")) / "System32" / "iexpress.exe"
    if not iexpress.exists():
        return None
    staging = DIST / "sfx-src"
    staging.mkdir(parents=True, exist_ok=True)
    shutil.copy2(exe, staging / "mic-tray.exe")
    (staging / "install.cmd").write_text(
        "@echo off\r\n"
        "set DEST=%LOCALAPPDATA%\\Programs\\Mic Tray\r\n"
        "mkdir \"%DEST%\" 2>nul\r\n"
        "copy /Y \"%~dp0mic-tray.exe\" \"%DEST%\\mic-tray.exe\" >nul\r\n"
        "powershell -NoProfile -ExecutionPolicy Bypass -Command "
        "\"$d=[Environment]::GetFolderPath('Programs');"
        "$p=Join-Path $env:LOCALAPPDATA 'Programs\\Mic Tray\\mic-tray.exe';"
        "$s=(New-Object -ComObject WScript.Shell).CreateShortcut((Join-Path $d 'Mic Tray.lnk'));"
        "$s.TargetPath=$p;$s.IconLocation=$p;$s.Save()\"\r\n"
        "start \"\" \"%DEST%\\mic-tray.exe\"\r\n",
        encoding="ascii",
    )
    out = DIST / f"{APP}-{VERSION}-windows-x64-setup.exe"
    src = str(staging.resolve())
    if not src.endswith("\\"):
        src += "\\"
    sed = DIST / "mic-tray.sed"
    sed.write_text(
        "[Version]\n"
        "Class=IEXPRESS\n"
        "SEDVersion=3\n"
        "[Options]\n"
        "PackagePurpose=InstallApp\n"
        "ShowInstallProgramWindow=1\n"
        "HideExtractAnimation=1\n"
        "UseLongFileName=1\n"
        "InsideCompressed=0\n"
        "CAB_FixedSize=0\n"
        "CAB_ResvCodeSigning=0\n"
        "RebootMode=N\n"
        "InstallPrompt=%InstallPrompt%\n"
        "DisplayLicense=%DisplayLicense%\n"
        "FinishMessage=%FinishMessage%\n"
        "TargetName=%TargetName%\n"
        "FriendlyName=%FriendlyName%\n"
        "AppLaunched=%AppLaunched%\n"
        "PostInstallCmd=%PostInstallCmd%\n"
        "AdminQuietInstCmd=%AdminQuietInstCmd%\n"
        "UserQuietInstCmd=%UserQuietInstCmd%\n"
        "SourceFiles=SourceFiles\n"
        "[Strings]\n"
        "InstallPrompt=\n"
        "DisplayLicense=\n"
        "FinishMessage=\n"
        f"TargetName={out}\n"
        "FriendlyName=Mic Tray\n"
        "AppLaunched=install.cmd\n"
        "PostInstallCmd=<None>\n"
        "AdminQuietInstCmd=\n"
        "UserQuietInstCmd=\n"
        'FILE0="mic-tray.exe"\n'
        'FILE1="install.cmd"\n'
        "[SourceFiles]\n"
        f"SourceFiles0={src}\n"
        "[SourceFiles0]\n"
        "%FILE0%=\n"
        "%FILE1%=\n",
        encoding="ascii",
    )
    r = subprocess.run([str(iexpress), "/N", "/Q", str(sed)], check=False)
    if r.returncode != 0 or not out.exists():
        return None
    return out


def package_windows(exe: Path, ico: Path):
    DIST.mkdir(parents=True, exist_ok=True)
    portable = DIST / f"{APP}-{VERSION}-windows-x64.exe"
    shutil.copy2(exe, portable)
    zpath = DIST / f"{APP}-{VERSION}-windows-x64.zip"
    with zipfile.ZipFile(zpath, "w", zipfile.ZIP_DEFLATED) as z:
        z.write(exe, "mic-tray.exe")
    iss = DIST / "mic-tray.iss"
    nsi = DIST / "mic-tray.nsi"
    write_iss(iss, exe, ico)
    write_nsi(nsi, exe, ico)
    iscc = find_iscc()
    nsis = find_makensis()
    if iscc:
        run([iscc, str(iss)])
    elif nsis:
        run([nsis, str(nsi)])
    else:
        sfx = package_iexpress(exe)
        if sfx:
            print("installer:", sfx)
        else:
            print("no Inno Setup/NSIS/IExpress; wrote", iss, nsi)


def ar_header(name: str, size: int, mode: int = 0o100644) -> bytes:
    return (
        name.encode()[:16].ljust(16)
        + str(int(time.time())).encode().ljust(12)
        + b"0".ljust(6)
        + b"0".ljust(6)
        + oct(mode)[2:].encode().ljust(8)
        + str(size).encode().ljust(10)
        + b"`\n"
    )


def write_deb(out: Path, binary: Path, arch: str):
    data_buf = io.BytesIO()
    with tarfile.open(fileobj=data_buf, mode="w:gz") as tar:

        def add_bytes(name: str, data: bytes, mode: int):
            info = tarfile.TarInfo(name)
            info.size = len(data)
            info.mode = mode
            info.mtime = int(time.time())
            tar.addfile(info, io.BytesIO(data))

        bindata = binary.read_bytes()
        add_bytes("./usr/bin/mic-tray", bindata, 0o755)
        desktop = (RES / "mic-tray.desktop").read_bytes()
        add_bytes("./usr/share/applications/mic-tray.desktop", desktop, 0o644)
        png = (RES / "mic_on.png").read_bytes()
        add_bytes("./usr/share/icons/hicolor/48x48/apps/mic-tray.png", png, 0o644)
    data = data_buf.getvalue()
    control = f"""Package: mic-tray
Version: {VERSION}
Section: sound
Priority: optional
Architecture: {arch}
Depends: libgtk-3-0, libpulse0
Recommends: libayatana-appindicator3-1
Maintainer: Mic Tray <mic-tray@local>
Description: Microphone mute, volume, and device switching from the system tray
""".encode()
    md5 = f"{__import__('hashlib').md5(binary.read_bytes()).hexdigest()}  usr/bin/mic-tray\n".encode()
    ctrl_buf = io.BytesIO()
    with tarfile.open(fileobj=ctrl_buf, mode="w:gz") as tar:
        for name, payload in (("control", control), ("md5sums", md5)):
            info = tarfile.TarInfo("./" + name)
            info.size = len(payload)
            info.mode = 0o644
            info.mtime = int(time.time())
            tar.addfile(info, io.BytesIO(payload))
    ctrl = ctrl_buf.getvalue()
    debian = b"2.0\n"
    parts = [(b"debian-binary", debian), (b"control.tar.gz", ctrl), (b"data.tar.gz", data)]
    out.parent.mkdir(parents=True, exist_ok=True)
    with out.open("wb") as f:
        f.write(b"!<arch>\n")
        for name, payload in parts:
            f.write(ar_header(name.decode(), len(payload)))
            f.write(payload)
            if len(payload) % 2:
                f.write(b"\n")
    print("deb:", out)


def write_tarball(out: Path, binary: Path):
    with tarfile.open(out, "w:gz") as tar:
        info = tarfile.TarInfo("mic-tray/mic-tray")
        data = binary.read_bytes()
        info.size = len(data)
        info.mode = 0o755
        info.mtime = int(time.time())
        tar.addfile(info, io.BytesIO(data))
        for src, dest in (
            (RES / "mic-tray.desktop", "mic-tray/mic-tray.desktop"),
            (RES / "mic_on.png", "mic-tray/mic-tray.png"),
        ):
            t = tarfile.TarInfo(dest)
            b = src.read_bytes()
            t.size = len(b)
            t.mode = 0o644
            t.mtime = int(time.time())
            tar.addfile(t, io.BytesIO(b))
    print("tar:", out)


def write_rpm_spec(spec: Path, binary: Path, arch: str) -> str:
    return f"""Name: mic-tray
Version: {VERSION}
Release: 1
Summary: Microphone tray
License: MIT
BuildArch: {arch}
Requires: gtk3, pulseaudio-libs
%description
Microphone mute, volume, and device switching from the system tray.
%install
mkdir -p %{{buildroot}}/usr/bin
install -m 755 {binary.as_posix()} %{{buildroot}}/usr/bin/mic-tray
mkdir -p %{{buildroot}}/usr/share/applications
install -m 644 {(RES / 'mic-tray.desktop').as_posix()} %{{buildroot}}/usr/share/applications/mic-tray.desktop
mkdir -p %{{buildroot}}/usr/share/icons/hicolor/48x48/apps
install -m 644 {(RES / 'mic_on.png').as_posix()} %{{buildroot}}/usr/share/icons/hicolor/48x48/apps/mic-tray.png
%files
/usr/bin/mic-tray
/usr/share/applications/mic-tray.desktop
/usr/share/icons/hicolor/48x48/apps/mic-tray.png
"""


def package_linux(binary: Path, arch: str = "amd64"):
    DIST.mkdir(parents=True, exist_ok=True)
    binary.chmod(binary.stat().st_mode | stat.S_IEXEC)
    write_tarball(DIST / f"{APP}-{VERSION}-linux-x64.tar.gz", binary)
    write_deb(DIST / f"{APP}_{VERSION}_{arch}.deb", binary, arch)
    rpmbuild = which("rpmbuild")
    if rpmbuild:
        rpm_arch = "x86_64" if arch in ("amd64", "x86_64") else arch
        spec = DIST / "mic-tray.spec"
        spec.write_text(write_rpm_spec(spec, binary, rpm_arch), encoding="utf-8")
        top = DIST / "rpmbuild"
        for sub in ("BUILD", "RPMS", "SOURCES", "SPECS", "BUILDROOT"):
            (top / sub).mkdir(parents=True, exist_ok=True)
        run(
            [
                rpmbuild,
                "--define",
                f"_topdir {top}",
                "--buildroot",
                str(top / "BUILDROOT"),
                "-bb",
                str(spec),
            ],
            check=False,
        )
        for rpm in (top / "RPMS").rglob("*.rpm"):
            shutil.copy2(rpm, DIST / rpm.name)
            print("rpm:", DIST / rpm.name)
    else:
        print("rpmbuild not found; skipped rpm")


def build_windows():
    ico = ensure_icons()
    cc, cxx = find_clang(windows=True)
    env = vcvars_env() if os.name == "nt" else os.environ.copy()
    if os.name == "nt" and not env:
        raise SystemExit("MSVC build tools required for Clang (clang-cl)")
    extra: list[str] = []
    if os.name != "nt":
        extra += [
            "-DCMAKE_SYSTEM_NAME=Windows",
            "-DCMAKE_SYSTEM_PROCESSOR=x86_64",
            f"-DCMAKE_C_COMPILER_TARGET=x86_64-w64-windows-gnu",
            f"-DCMAKE_CXX_COMPILER_TARGET=x86_64-w64-windows-gnu",
            "-DCMAKE_RC_COMPILER=x86_64-w64-mingw32-windres",
        ]
        mingw_cc = which("x86_64-w64-mingw32-clang") or which("x86_64-w64-mingw32-gcc")
        mingw_cxx = which("x86_64-w64-mingw32-clang++") or which("x86_64-w64-mingw32-g++")
        if mingw_cxx:
            cc, cxx = mingw_cc or cc, mingw_cxx
    build_dir = DIST / "build-windows"
    cmake_configure_build(build_dir, cc, cxx, env, extra)
    exe = built_exe(build_dir, windows=True)
    package_windows(exe, ico)
    return exe


def build_linux_native():
    ensure_icons()
    cc, cxx = find_clang(windows=False)
    build_dir = DIST / "build-linux"
    cmake_configure_build(build_dir, cc, cxx, os.environ.copy(), [])
    binary = built_exe(build_dir, windows=False)
    arch = "amd64"
    uname = subprocess.check_output(["uname", "-m"], text=True).strip()
    if uname in ("aarch64", "arm64"):
        arch = "arm64"
    package_linux(binary, arch)
    return binary


def linux_via_wsl():
    if not which("wsl"):
        return False
    script = wsl_path(ROOT / "build.py")
    root = wsl_path(ROOT)
    r = subprocess.run(
        [
            "wsl",
            "-e",
            "bash",
            "-lc",
            f"cd '{root}' && python3 '{script}' --linux-native",
        ]
    )
    return r.returncode == 0


def linux_via_docker():
    if not which("docker"):
        return False
    pkgs = "clang cmake ninja-build pkg-config libpulse-dev libgtk-3-dev libayatana-appindicator3-dev python3"
    r = subprocess.run(
        [
            "docker",
            "run",
            "--rm",
            "-v",
            f"{ROOT}:/src",
            "-w",
            "/src",
            "ubuntu:24.04",
            "bash",
            "-lc",
            f"apt-get update -qq && DEBIAN_FRONTEND=noninteractive apt-get install -y -qq {pkgs} && python3 build.py --linux-native",
        ]
    )
    return r.returncode == 0


def linux_via_sysroot():
    sysroot = os.environ.get("MIC_TRAY_LINUX_SYSROOT")
    if not sysroot:
        return False
    ensure_icons()
    cc, cxx = find_clang(windows=True)
    extra = [
        "-DCMAKE_SYSTEM_NAME=Linux",
        "-DCMAKE_SYSTEM_PROCESSOR=x86_64",
        "-DCMAKE_C_COMPILER_TARGET=x86_64-unknown-linux-gnu",
        "-DCMAKE_CXX_COMPILER_TARGET=x86_64-unknown-linux-gnu",
        f"-DCMAKE_SYSROOT={sysroot}",
        "-DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER",
        "-DCMAKE_FIND_ROOT_PATH_MODE_LIBRARY=ONLY",
        "-DCMAKE_FIND_ROOT_PATH_MODE_INCLUDE=ONLY",
    ]
    build_dir = DIST / "build-linux-cross"
    cmake_configure_build(build_dir, cc, cxx, os.environ.copy(), extra)
    binary = built_exe(build_dir, windows=False)
    package_linux(binary)
    return True


def build_linux():
    if os.name != "nt" and sys.platform.startswith("linux"):
        return build_linux_native()
    if linux_via_wsl():
        return True
    if linux_via_docker():
        return True
    if linux_via_sysroot():
        return True
    print("Linux build skipped (install WSL, Docker, or set MIC_TRAY_LINUX_SYSROOT)")
    return False


def main():
    ap = argparse.ArgumentParser(description="Build and package mic-tray into ./dist")
    ap.add_argument("--icons", action="store_true")
    ap.add_argument("--windows", action="store_true")
    ap.add_argument("--linux", action="store_true")
    ap.add_argument("--linux-native", action="store_true")
    ap.add_argument("--all", action="store_true")
    args = ap.parse_args()
    DIST.mkdir(parents=True, exist_ok=True)
    if args.icons:
        ensure_icons()
        return
    if args.linux_native:
        build_linux_native()
        return
    do_win = args.windows or args.all or not (args.windows or args.linux)
    do_linux = args.linux or args.all or not (args.windows or args.linux)
    if args.all:
        do_win = do_linux = True
    if do_win:
        if os.name == "nt" or which("x86_64-w64-mingw32-clang++") or which("x86_64-w64-mingw32-g++"):
            build_windows()
        else:
            print("Windows build skipped (need Windows or MinGW Clang)")
    if do_linux:
        build_linux()
    print("output:", DIST)


if __name__ == "__main__":
    main()
