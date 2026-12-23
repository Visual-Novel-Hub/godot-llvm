"""List the engine methods that a compiled script can call by their C++ name.

Every method that Godot registers with a plain bind_method or
bind_static_method call qualifies. The
registry is compiled with the engine headers, so the C++ compiler rejects
private and overloaded methods on its own. See EngineCall in runtime.h.
"""
from pathlib import Path
import re
import sys

BIND = re.compile(r'\s*(?:::)?ClassDB::bind_method\((?:D_METHOD\()?"(\w+)".*?\),\s*&([\w:]+)::(\w+)')
STATIC = re.compile(r'\s*(?:::)?ClassDB::bind_static_method\((?:"\w+"|\w+::get_class_static\(\)), (?:D_METHOD\()?"(\w+)".*?\),\s*&([\w:]+)::(\w+)')
INCLUDE = re.compile(r'\s*#include "((?:core|scene|servers)/[\w/]+(?:\.gen)?\.h)"')


def guard(header):
    """Directories that a template can leave out, so their symbols do not exist."""
    macros = []
    for dimension in ("2D", "3D"):
        low = dimension.lower()
        if not re.search(rf"/{low}/|_{low}/", header):
            continue
        if header.startswith("scene/"):
            macros.append(f"_{dimension}_DISABLED")
        if re.search(r"physics|shape", header):
            macros.append(f"PHYSICS_{dimension}_DISABLED")
        if "navigation" in header:
            macros.append(f"NAVIGATION_{dimension}_DISABLED")
    if "/xr" in header:
        macros.append("XR_DISABLED")
    return " && ".join(f"!defined({m})" for m in macros) or "1"


def lines(path):
    """Yield the lines outside conditional blocks. Those can vanish from a template."""
    depth = 0
    for line in path.read_text(encoding="utf-8").splitlines():
        directive = re.match(r"\s*#\s*(if|endif)", line)
        if directive:
            depth += 1 if directive[1] == "if" else -1
        elif not depth:
            yield line


def classes(root):
    """Map a registered class to its qualified C++ name and header."""
    # The root class declares itself without the macro.
    found = {"Object": ("::Object", "core/object/object.h")}
    for top in ("core", "scene", "servers"):
        for path in sorted((root / top).rglob("*.h")):
            scope, depth = [], 0
            for line in path.read_text(encoding="utf-8").splitlines():
                code = line.split("//")[0]
                if match := re.match(r"namespace (\w+) \{", code):
                    scope.append((match[1], depth))
                elif match := re.match(r"\s+GD(?:SOFT)?CLASS\((\w+),", code):
                    qualified = "::".join(["", *(name for name, _ in scope), match[1]])
                    found[match[1]] = (qualified, path.relative_to(root).as_posix())
                depth += code.count("{") - code.count("}")
                while scope and depth <= scope[-1][1]:
                    scope.pop()
    return found


def generate(root):
    known = classes(root)
    methods, includes = {}, {}
    for top in ("core", "scene", "servers"):
        for path in sorted((root / top).rglob("*.cpp")):
            text = list(lines(path))
            used = set()
            for line in text:
                if match := BIND.match(line) or STATIC.match(line):
                    script, cls, name = match.groups()
                    cls = cls.split("::")[-1]
                    if cls in known:
                        methods.setdefault(cls, {})[script] = name
                        used.add(cls)
            # Godot binds a method where its argument types are complete.
            for cls in used:
                includes.setdefault(cls, set()).update(m[1] for line in text if (m := INCLUDE.match(line)))
    for cls in sorted(methods):
        qualified, header = known[cls]
        headers = [header, *sorted(includes[cls] - {header})]
        names = " ".join(s if s == c else f"{s}={c}" for s, c in sorted(methods[cls].items()))
        # MSVC limits the length of one literal.
        names = '" "'.join(names[i:i + 8000] for i in range(0, len(names), 8000))
        yield f'{{ "{cls}", "{qualified}", "{guard(header)}", "{" ".join(headers)}", "{names}" }},'


if __name__ == "__main__":
    dest = Path(__file__).with_name("engine_methods.gen.inc")
    content = "\n".join(generate(Path(sys.argv[1]))) + "\n"
    if not dest.exists() or dest.read_text(encoding="utf-8") != content:
        dest.write_text(content, encoding="utf-8")
