import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()
example = Path(__file__).resolve().parents[1] / "examples/packages"


def run(*args, error=None):
    proc = subprocess.run([compiler, *args], cwd=app, text=True,
                          capture_output=True, timeout=15)
    if error:
        assert proc.returncode and error in proc.stderr, proc
    else:
        assert proc.returncode == 0, proc
    return proc.stdout


with tempfile.TemporaryDirectory(prefix="package test ") as tmp:
    root = Path(tmp) / "copy"
    shutil.copytree(example, root)
    app = root / "app"
    lock = app / "alloy.lock"
    expected = lock.read_bytes()
    assert "units 1.2.0" in run("package", "--locked")
    lock.unlink()
    run("package", "--locked", error="missing or stale")
    run("package")
    assert lock.read_bytes() == expected
    assert "PASS full_scale" in run("test", "main.alloy")
    run("object", "--target=thumbv8m.main-none-eabi", "main.alloy", "app.o")
    (app / "build.alloy").write_text('#run { build_test("main.alloy"); }')
    run("project")
    source = app / "main.alloy"
    original = source.read_text()
    source.write_text('#import "@units";')
    run("check", source, error="undeclared package")
    source.write_text(original)
    units = root / "units/alloy.json"
    data = json.loads(units.read_text())
    units.write_text(json.dumps(data))
    run("check", source, error="stale lockfile")
    run("package", "--locked", error="stale lockfile")
    run("package")
    run("check", source)
    updated = lock.read_bytes()
    for changes, reason in [
        (dict(version="2.0.0"), "version mismatch"),
        (dict(version="1.2.*"), "exact"),
        (dict(entry="../sensor/sensor.alloy"), "escapes"),
        (dict(name="another"), "name mismatch"),
        (dict(dependencies={"sensor": {"path": "../sensor", "version": "1.0.0"}}),
         "cyclic package"),
        (dict(dependencies={"other": {"path": "../missing", "version": "1.0.0"}}),
         "missing dependency")
    ]:
        units.write_text(json.dumps({**data, **changes}))
        run("package", error=reason)
        assert lock.read_bytes() == updated
    units.write_text(json.dumps(data))
    shutil.copytree(root / "units", root / "second")
    manifest = app / "alloy.json"
    pkg = json.loads(manifest.read_text())
    pkg["dependencies"]["units"] = {"path": "../second", "version": "1.2.0"}
    manifest.write_text(json.dumps(pkg))
    run("package", error="conflicting sources")
    pkg["dependencies"]["units"]["path"] = "../units"
    manifest.write_text(json.dumps(pkg))
    source.write_text('#import "@units";\n' + original)
    run("package")
    run("check", source)
