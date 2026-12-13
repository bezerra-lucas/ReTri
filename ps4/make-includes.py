"""Generate the same C string includes as the desktop Makefile."""
from pathlib import Path
import sys

root = Path(__file__).resolve().parents[1]
output = Path(sys.argv[1])
output.mkdir(parents=True, exist_ok=True)
inputs = {
    "hle_symbols.inc": "runtime/hle/hle_symbols.txt",
    "shader_variants.inc": "runtime/nvn/shader_variants.txt",
    "shader_variants_other.inc": "runtime/nvn/shader_variants_eow.txt",
    "smaa_hlsl.inc": "third_party/smaa/SMAA.hlsl",
}
for name, source in inputs.items():
    data = (root / source).read_bytes().replace(b"\r", b"")
    if name == "smaa_hlsl.inc":
        data = bytes(byte if byte < 128 else ord("?") for byte in data)
        data = data.replace(b"\\", b"\\\\").replace(b'"', b'\\"')
    lines = [b'"' + line + b'\\n"\n' for line in data.splitlines()]
    if name != "smaa_hlsl.inc":
        lines.append(b'""\n')
    (output / name).write_bytes(b"".join(lines))
