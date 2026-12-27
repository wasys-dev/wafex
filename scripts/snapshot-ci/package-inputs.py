# SPDX-License-Identifier: MIT
"""Bundle the two FEX support archives referenced by the helper manifest."""
from pathlib import Path
import json
import shutil
import sys


def package(build, output):
    fex = Path(__file__).resolve().parents[2] / "External/FEX"
    manifests = [output / name for name in ("external-helpers-link-inputs.json", "softfloat-link-inputs.json")]
    manifest = json.loads(manifests[0].read_text())
    if manifest != json.loads(manifests[1].read_text()):
        raise ValueError("helper manifests disagree")
    libs = [Path(name) for name in manifest["supportLibs"]]
    if len(libs) != 2 or {p.name for p in libs} != {"libcephes_128bit.a", "libsoftfloat_3e.a"}:
        raise ValueError(f"unexpected support libraries: {libs}")
    for lib in libs:
        source = (build / lib).resolve(strict=True)
        if not source.is_relative_to(build):
            raise ValueError(f"support archive outside SDK build: {lib}")
        shutil.copyfile(source, output / lib.name)
    manifest["supportLibs"] = [p.name for p in libs]
    for name in manifest["objects"] + manifest["supportLibs"]:
        if Path(name).name != name or not (output / name).is_file():
            raise ValueError(f"missing or non-portable link input: {name}")
    for path in manifests:
        path.write_text(json.dumps(manifest, indent=2) + "\n")
    shutil.copyfile(fex / "External/cephes/LICENSE", output / "LICENSE-cephes")
    header = (fex / "External/SoftFloat-3e/include/SoftFloat-3e/softfloat.h").read_text()
    notice, end, _ = header.partition("*/")
    if not end or "THIS SOFTWARE IS PROVIDED" not in notice:
        raise ValueError("unexpected SoftFloat notice")
    (output / "LICENSE-SoftFloat").write_text(notice + end + "\n")
    shutil.copyfile(fex / "LICENSE", output / "LICENSE-FEX")
    shutil.copyfile(fex.parent.parent / "LICENSE", output / "LICENSE-wafex")


if __name__ == "__main__":
    package(*(Path(x).resolve(strict=True) for x in sys.argv[1:]))
