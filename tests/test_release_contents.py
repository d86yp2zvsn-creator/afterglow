"""Release content checks: every runtime entry point, its local import closure, the launcher's
script paths and the data files they read must ship and must not be caught by the shared
packaging/release_exclude.txt list."""
import ast
import fnmatch
import re
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
EXCLUDE_FILE = REPO / "packaging" / "release_exclude.txt"
RUNTIME_ROOTS = ("scripts", "lifter", "third_party/a64-kit", "host")
ENTRY_POINTS = (
    "scripts/build.py",
    "scripts/lift.py",
    "scripts/build_vk.py",
    "third_party/a64-kit/lift/build_emit.py",
    "scripts/converter/agconvert.py",
    "scripts/afterglow.sh",
)
SEARCH_ROOTS = (
    ".",
    "scripts",
    "lifter",
    "scripts/win",
    "third_party/a64-kit",
    "third_party/a64-kit/lift",
    "third_party/a64-kit/tools",
    "third_party/a64-kit/hos",
    "third_party/a64-kit/rt",
)


def read_excludes():
    patterns = []
    for line in EXCLUDE_FILE.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if line and not line.startswith("#"):
            patterns.append(line)
    return tuple(patterns)


EXCLUDES = read_excludes()


def excluded(rel):
    return any(fnmatch.fnmatchcase(rel, pat) for pat in EXCLUDES)


def runtime_python_files():
    out = []
    for root in RUNTIME_ROOTS:
        for path in (REPO / root).rglob("*.py"):
            if "__pycache__" not in path.parts:
                out.append(path.relative_to(REPO).as_posix())
    return sorted(out)


def module_index():
    """Map importable dotted module names to repo-relative files via the runtime sys.path roots
    (including env.LIFTER_PATHS, kit.py's a64-kit subdirs and scripts/win for lz4)."""
    index = {}
    for rel in runtime_python_files():
        path = Path(rel)
        for root in SEARCH_ROOTS:
            base = (REPO / root).resolve()
            full = (REPO / rel).resolve()
            try:
                sub = full.relative_to(base)
            except ValueError:
                continue
            if sub.name == "__init__.py":
                parts = sub.parent.parts
            else:
                parts = sub.with_suffix("").parts
            if not parts:
                continue
            index.setdefault(".".join(parts), rel)
    return index


def imported_modules(path):
    tree = ast.parse((REPO / path).read_text(encoding="utf-8"), filename=path)
    names = set()
    for node in ast.walk(tree):
        if isinstance(node, ast.Import):
            for alias in node.names:
                names.add(alias.name)
        elif isinstance(node, ast.ImportFrom) and node.level == 0 and node.module:
            names.add(node.module)
            for alias in node.names:
                if alias.name != "*":
                    names.add(node.module + "." + alias.name)
    return names


def local_import_closure(entries):
    index = module_index()
    seen_files = set()
    seen_modules = set()
    queue = list(entries)
    while queue:
        rel = queue.pop()
        if rel in seen_files:
            continue
        seen_files.add(rel)
        for mod in imported_modules(rel):
            if mod in seen_modules:
                continue
            seen_modules.add(mod)
            target = index.get(mod)
            if target and target not in seen_files:
                queue.append(target)
            # importing lz4.block also executes the package's lz4/__init__.py
            parts = mod.split(".")
            for i in range(1, len(parts)):
                pkg = index.get(".".join(parts[:i]))
                if pkg and pkg not in seen_files:
                    queue.append(pkg)
    return seen_files, seen_modules


class TestReleaseContents(unittest.TestCase):
    def test_exclude_file_shape(self):
        self.assertTrue(EXCLUDES)
        self.assertEqual(len(EXCLUDES), len(set(EXCLUDES)))
        for pat in EXCLUDES:
            self.assertFalse(pat.startswith("/"), pat)
            self.assertNotEqual(pat, "*")

    def test_packagers_share_the_exclude_file(self):
        for rel in ("packaging/appimage/make_appimage.sh",
                    "packaging/fhs/install_fhs.sh",
                    "scripts/converter/make_bundle.py"):
            self.assertIn("release_exclude.txt", (REPO / rel).read_text(encoding="utf-8"), rel)

    def test_entry_points_ship_and_are_not_excluded(self):
        for rel in ENTRY_POINTS:
            self.assertTrue((REPO / rel).is_file(), rel)
            self.assertFalse(excluded(rel), rel)

    def test_python_import_closure_ships(self):
        entries = [rel for rel in ENTRY_POINTS if rel.endswith(".py")]
        closure, modules = local_import_closure(entries)
        expected = {
            "scripts/env.py",
            "scripts/progress.py",
            "scripts/overload_check.py",
            "scripts/win/lz4/block.py",
            "scripts/win/lz4/__init__.py",
            "scripts/build_speed.py",
            "scripts/win_build.py",
            "third_party/a64-kit/lift/a64emit.py",
            "third_party/a64-kit/lift/a64_lift.py",
            "third_party/a64-kit/tools/toolchain.py",
            "third_party/a64-kit/hos/nx_image.py",
        }
        self.assertTrue(expected <= closure, "missing closure: %s" % sorted(expected - closure))
        # The runtime roots include env.LIFTER_PATHS and scripts/win; these imports must resolve.
        for mod in ("env", "lz4.block", "a64emit", "nx_image", "a64_lift", "build"):
            self.assertIn(mod, modules)
        for rel in sorted(closure):
            self.assertTrue((REPO / rel).is_file(), rel)
            self.assertFalse(excluded(rel), rel)

    def test_afterglow_shell_targets_ship(self):
        text = (REPO / "scripts/afterglow.sh").read_text(encoding="utf-8")
        refs = set(re.findall(r"\$share/(scripts/[A-Za-z0-9_./-]+\.(?:py|sh))", text))
        self.assertIn("scripts/lift.py", refs)
        self.assertIn("scripts/build.py", refs)
        for rel in refs:
            self.assertTrue((REPO / rel).is_file(), rel)
            self.assertFalse(excluded(rel), rel)
        self.assertNotIn("online_standin", text)

    def test_launcher_script_paths_ship(self):
        rust = {}
        for path in sorted((REPO / "tools/launcher/src").rglob("*.rs")):
            rust[path.relative_to(REPO).as_posix()] = path.read_text(encoding="utf-8")
        combined = "\n".join(rust.values())
        quoted = set(re.findall(r'PathBuf::from\("(scripts/[^"]+)"\)', combined))
        joined = set(re.findall(r'\.join\("(scripts)"\)\.join\("([^"]+)"\)', combined))
        paths = {p for p in (quoted | {f"{a}/{b}" for a, b in joined})
                 if p.endswith((".py", ".sh"))}
        expected = {"scripts/build.py", "scripts/lift.py", "scripts/build_vk.py", "scripts/afterglow.sh"}
        self.assertTrue(expected <= paths, "launcher refs: %s" % sorted(paths))
        for rel in sorted(paths):
            self.assertTrue((REPO / rel).is_file(), rel)
            self.assertFalse(excluded(rel), rel)
        self.assertNotIn("scripts/online_standin.py", paths)
        self.assertIn("scripts/online_standin.py", rust["tools/launcher/src/standin.rs"])  # help text only
        self.assertIn("standin.json", rust["tools/launcher/src/standin.rs"])

    def test_runtime_data_files_ship(self):
        for rel in (
            "scripts/hooks/dusk_plugin.txt",
            "scripts/hooks/speed.txt",
            "branding/afterglow-sigil.svg",
            "scripts/win/svg_icon.cpp",
            "scripts/win/lz4/__init__.py",
            "scripts/win/lz4/block.py",
        ):
            self.assertTrue((REPO / rel).is_file(), rel)
            self.assertFalse(excluded(rel), rel)

    def test_inventory_has_no_broken_exclusion(self):
        # every non-wildcard exclusion should correspond to a real tracked file or directory;
        # this catches typos after files are renamed (git ls-files without git fallback).
        for pat in EXCLUDES:
            if "*" in pat or "?" in pat or "[" in pat:
                continue
            self.assertTrue((REPO / pat).exists(), pat)


if __name__ == "__main__":
    unittest.main()
