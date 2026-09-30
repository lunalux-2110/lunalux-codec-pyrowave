#!/usr/bin/env python3
"""Rebuild one shader module inside the vendored slangmosh.hpp.

Upstream commits `vendor/pyrowave/vulkan/shaders/slangmosh.hpp` as
pre-generated SPIR-V, which is the reason this repo needs no shader
toolchain to build: there is no `slangc` step to reproduce, and a clean
clone compiles with nothing but a C++ compiler.

`vendor/patches/vulkan/zero-sign-bank-padding.patch` and
`rdo-frame-tag.patch` break that arrangement. They change shaders -- they
have to, because what they change is in a shader -- and a change to a
`.comp` file does not reach the build unless the SPIR-V is regenerated. So
this script exists: run it once per patched shader after applying the
patches, commit the result, and the no-toolchain property is restored for
everyone who clones afterwards.

What it does, and what it deliberately does NOT do:

  - It compiles ONE shader with `glslangValidator` and splices the module
    into the bank, **appending** it rather than replacing it in place. Every
    other module's offset is therefore untouched, and the diff against
    upstream's generated file is one appended block plus one changed line.
    The superseded module's words stay in the bank as dead weight (about
    12 KB); paying that is worth not rewriting ten thousand offsets.

  - It does NOT regenerate the reflection bank, and does not need to: that
    is Granite's serialised resource layout -- descriptor bindings, push
    constant range, specialisation constants -- and neither patch changes
    any of them. (That is why the frame tag travels in a buffer rather than
    a push constant.) If a future patch changes a binding or a push range,
    this script is not the tool for it; regenerate with upstream's own
    `slangmosh.sh`.

  - It does NOT run as part of the build. `vendor/` is committed and a clean
    clone builds with no network and no shader compiler.

Usage:

    scripts/vendor-spirv.py block_packing
    scripts/vendor-spirv.py analyze_rate_control
    scripts/vendor-spirv.py resolve_rate_control

Needs `glslangValidator` on PATH (Ubuntu: glslang-tools). Record the version
it was run with in vendor/VENDORING.md -- SPIR-V from two glslang versions is
not byte-identical, and the committed header is the artifact of one of them.
"""

import os
import re
import subprocess
import sys
import tempfile

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SHADERS = os.path.join(REPO, "vendor", "pyrowave", "vulkan", "shaders")
HEADER = os.path.join(SHADERS, "slangmosh.hpp")


def compile_spirv(name):
    source = os.path.join(SHADERS, name + ".comp")
    if not os.path.exists(source):
        sys.exit("no such shader: " + source)

    text = open(source).read()
    lines = text.split("\n")
    if not lines[0].startswith("#version"):
        sys.exit("expected a #version line at the top of " + source)

    # glslangValidator refuses `#include` unless the shader asks for the
    # extension, and upstream's shaders do not -- slangmosh's own front end
    # does not require it. Injecting the line into a copy keeps the vendored
    # source exactly as upstream wrote it (plus our patch) rather than
    # carrying a second, unrelated divergence.
    injected = "\n".join(
        [lines[0], "#extension GL_GOOGLE_include_directive : require"] + lines[1:])

    with tempfile.TemporaryDirectory() as tmp:
        staged = os.path.join(SHADERS, ".slangmosh-regen.comp")
        out = os.path.join(tmp, name + ".spv")
        try:
            open(staged, "w").write(injected)
            subprocess.run(
                ["glslangValidator", "-V", "--target-env", "vulkan1.3",
                 "-I" + SHADERS, "-o", out, staged],
                check=True)
            return open(out, "rb").read()
        finally:
            if os.path.exists(staged):
                os.remove(staged)


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: scripts/vendor-spirv.py <shader-name>")
    name = sys.argv[1]

    blob = compile_spirv(name)
    if len(blob) % 4:
        sys.exit("SPIR-V is not a whole number of words")
    words = [int.from_bytes(blob[i:i + 4], "little") for i in range(0, len(blob), 4)]

    header = open(HEADER).read()

    # Where the bank ends, and how long it already is.
    start = header.index("static const uint32_t spirv_bank[] =\n{\n")
    body_start = header.index("{\n", start) + 2
    body_end = header.index("\n};\n", body_start)
    body = header[body_start:body_end]
    existing = len(re.findall(r"0x[0-9a-fA-F]{8}u", body))

    # The one call site that names this module. There must be exactly one:
    # a shader with variants has several, and this script is not written for
    # that case.
    call = re.compile(
        r"(this->" + re.escape(name) + r" = device\.request_program\(spirv_bank \+ )(\d+)(, )(\d+)(, &layout\);)")
    hits = call.findall(header)
    if len(hits) != 1:
        sys.exit("expected exactly one request_program for %s, found %d" % (name, len(hits)))

    rows = []
    for i in range(0, len(words), 8):
        rows.append("\t" + " ".join("0x%08xu," % w for w in words[i:i + 8]))
    appended = ("\n\t// LunaLux: %s, rebuilt from the patched shader source by\n"
                "\t// scripts/vendor-spirv.py. Appended rather than spliced in place so\n"
                "\t// that no other module's offset moves; the superseded words above\n"
                "\t// are dead and are left where they are.\n" % name) + "\n".join(rows)

    header = header[:body_end] + appended + header[body_end:]
    header = call.sub(lambda m: m.group(1) + str(existing) + m.group(3) + str(len(blob)) + m.group(5),
                      header, count=1)

    open(HEADER, "w").write(header)
    print("%s: %d words (%d bytes) appended at spirv_bank + %d" %
          (name, len(words), len(blob), existing))


if __name__ == "__main__":
    main()
