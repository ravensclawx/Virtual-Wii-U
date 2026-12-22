"""Finish the macdeployqt bundle and check dependencies before ad hoc signing."""
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys

contents = Path(sys.argv[1]).resolve() / "Contents"
resources = contents / "Resources"
frameworks = contents / "Frameworks"
main = contents / "MacOS/Virtual Wii U"
icd = resources / "vulkan/icd.d/MoltenVK_icd.json"
driver = json.loads(icd.read_text())["ICD"]["library_path"]
if (icd.parent / driver).resolve(strict=True) != frameworks / "libMoltenVK.dylib":
    sys.exit("MoltenVK driver must resolve inside the app")
if not (contents / "PlugIns/platforms/libqcocoa.dylib").is_file():
    sys.exit("Missing Cocoa platform plugin")


def output(*args):
    return subprocess.check_output(args, text=True).strip()


prefix = Path(output("brew", "--prefix"))
packages = set()
files = [main, *frameworks.glob("*.dylib"), *contents.glob("PlugIns/**/*.dylib")]
files += [f / "Versions/A" / f.stem for f in frameworks.glob("*.framework")]
for file in files:
    if file.is_symlink():
        continue
    if "arm64" not in output("lipo", "-archs", file).split():
        sys.exit(f"Apple silicon slice missing from {file.name}")
    edits = []
    for path in re.findall(r"cmd LC_RPATH\s+cmdsize \d+\s+path (.*?) \(offset", output("otool", "-l", file)):
        if path.startswith("/") and not path.startswith(("/usr/lib/", "/System/")):
            edits.extend(["-delete_rpath", path])
    if file.parent.name == "A":
        edits.extend(["-id", "@rpath/" + str(file.relative_to(frameworks))])
    if file.parent == frameworks and file.suffix == ".dylib":
        edits.extend(["-id", "@rpath/" + file.name])
    if edits:
        file.chmod(file.stat().st_mode | 0o200)
        subprocess.run(["install_name_tool", *edits, file], check=True)
    for line in output("otool", "-L", file).splitlines()[1:]:
        dep = line.strip().split(" (compatibility")[0]
        if dep.startswith(("/System/", "/usr/lib/")):
            continue
        target = Path(dep.replace("@executable_path", str(main.parent))
                         .replace("@loader_path", str(file.parent)).replace("@rpath", str(frameworks)))
        if not target.resolve(strict=True).is_relative_to(contents):
            sys.exit(f"External dependency in {file.name}: {dep}")
    if file == main:
        continue
    if file.parent == frameworks:
        original = prefix / "lib" / file.name
        if not original.exists():
            original = next((prefix / "opt").glob("*/lib/" + file.name))
        packages.add(original.resolve().relative_to(prefix / "Cellar").parts[:2])
    else:
        packages.add((prefix / "opt/qtbase").resolve().relative_to(prefix / "Cellar").parts[:2])

licenses = resources / "Licenses"
with (licenses / "Homebrew.txt").open("w") as manifest:
    for name, version in sorted(packages):
        root = prefix / "Cellar" / name / version
        print(name, version, "https://formulae.brew.sh/formula/" + name, file=manifest)
        for directory in (root, root / "share/licenses" / name):
            if not directory.is_dir():
                continue
            for path in directory.iterdir():
                if path.is_file() and path.name.lower().startswith(("license", "licence", "copying", "copyright", "notice", "lgpl")):
                    shutil.copyfile(path, licenses / (name + "-" + path.name))

# Homebrew's Qt bottle omits the top-level license files. Include the
# standard license texts already provided by the matching FFmpeg install.
for kind in ("LGPLv3", "GPLv3"):
    shutil.copyfile(licenses / ("ffmpeg-COPYING." + kind), licenses / ("qtbase-" + kind + ".txt"))
with (licenses / "qtbase-NOTICE.txt").open("w") as notice:
    print("Qt 6 framework libraries and plugins", file=notice)
    print("Copyright The Qt Company Ltd and other contributors", file=notice)
    print("This bundle uses dynamically linked Qt libraries under the GNU Lesser General Public License v3.", file=notice)
    print("See qtbase-LGPLv3.txt and qtbase-GPLv3.txt for the license texts.", file=notice)
    print("Qt source and build recipe: https://formulae.brew.sh/formula/qtbase", file=notice)
    print("The installed Qt version is listed in Homebrew.txt.", file=notice)
