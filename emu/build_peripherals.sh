#!/usr/bin/env bash
# Compiles emu/peripherals/**/*.cs into one assembly with a fixed name
# (emu/peripherals/bin/N0120Peripherals.dll) and copies it into the Renode folder.
set -euo pipefail

EMU_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$EMU_DIR/.." && pwd)"

resolve_renode_dir() {
    if [[ -n "${RENODE_DIR:-}" ]]; then
        if [[ -d "$RENODE_DIR" ]]; then
            echo "$RENODE_DIR"
            return 0
        fi
        echo "ERROR: RENODE_DIR does not exist: $RENODE_DIR" >&2
        return 1
    fi
    local local_dir="$ROOT/tools/renode/renode_1.17.1-portable"
    if [[ -d "$local_dir" ]]; then
        echo "$local_dir"
        return 0
    fi
    if command -v renode >/dev/null 2>&1; then
        local bin_path
        bin_path="$(command -v renode)"
        python3 -c 'import os,sys; print(os.path.dirname(os.path.realpath(sys.argv[1])))' "$bin_path"
        return 0
    fi
    echo "ERROR: Renode directory not found (checked RENODE_DIR, $local_dir, and PATH)." >&2
    return 1
}

RENODE_DIR_RESOLVED="$(resolve_renode_dir)"
SRC_DIR="$EMU_DIR/peripherals"
OUT_DIR="$SRC_DIR/bin"
OUT_DLL="$OUT_DIR/N0120Peripherals.dll"
RENODE_DLL="$RENODE_DIR_RESOLVED/N0120Peripherals.dll"
STAMP_FILE="$OUT_DIR/N0120Peripherals.buildstamp"

mkdir -p "$OUT_DIR"

sha256_file() {
    local f="$1"
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$f" | awk '{print $1}'
    elif command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$f" | awk '{print $1}'
    else
        python3 -c 'import hashlib,sys; print(hashlib.sha256(open(sys.argv[1],"rb").read()).hexdigest())' "$f"
    fi
}

copy_to_renode_folder() {
    local src="$1"
    local dst="$2"
    if [[ -f "$dst" ]]; then
        if [[ "$(sha256_file "$src")" == "$(sha256_file "$dst")" ]]; then
            return 0
        fi
    fi
    cp -f "$src" "$dst" || {
        echo "ERROR: Cannot update '$dst' (is Renode still running?). Close Renode and retry." >&2
        return 1
    }
}

# Collect sorted .cs sources (excluding bin/) and compute buildstamp portably via python3.
STAMP_TMP="$(mktemp)"
trap 'rm -f "$STAMP_TMP"' EXIT

SOURCES=()
while IFS= read -r line; do
    [[ -n "$line" ]] && SOURCES+=("$line")
done < <(python3 - "$SRC_DIR" "$OUT_DIR" "$STAMP_TMP" <<'PY'
import os, sys

src_dir = os.path.abspath(sys.argv[1])
out_dir = os.path.abspath(sys.argv[2])
stamp_tmp = sys.argv[3]

found = []
for root, dirs, files in os.walk(src_dir):
    if os.path.abspath(root).startswith(out_dir):
        continue
    for f in files:
        if f.endswith(".cs"):
            full = os.path.join(root, f)
            rel = os.path.relpath(full, src_dir).replace("\\", "/")
            found.append((rel, full))

found.sort(key=lambda x: x[0])
if not found:
    sys.stderr.write(f"ERROR: No .cs peripheral sources found under {src_dir}\n")
    sys.exit(1)

with open(stamp_tmp, "w", encoding="utf-8", newline="\n") as sf:
    for rel, full in found:
        st = os.stat(full)
        sf.write(f"{rel}|{st.st_mtime_ns}|{st.st_size}\n")
        print(full)
PY
)

if [[ -f "$OUT_DLL" && -f "$STAMP_FILE" ]] && cmp -s "$STAMP_TMP" "$STAMP_FILE"; then
    copy_to_renode_folder "$OUT_DLL" "$RENODE_DLL"
    echo "N0120Peripherals.dll is up to date"
    exit 0
fi

# Collect managed .dll references from the Renode directory (skip N0120Peripherals.dll and native DLLs).
REFS=()
while IFS= read -r line; do
    [[ -n "$line" ]] && REFS+=("$line")
done < <(python3 - "$RENODE_DIR_RESOLVED" <<'PY'
import os, struct, sys

renode_dir = sys.argv[1]

def is_managed_pe(path):
    try:
        with open(path, "rb") as f:
            if f.read(2) != b"MZ":
                return False
            f.seek(0x3C)
            pe_off = struct.unpack("<I", f.read(4))[0]
            f.seek(pe_off)
            if f.read(4) != b"PE\x00\x00":
                return False
            f.seek(pe_off + 24)
            magic = struct.unpack("<H", f.read(2))[0]
            # DataDirectory[14] = CLI Header (RVA, Size)
            dd_offset = pe_off + 24 + (96 if magic == 0x10B else 112) + 14 * 8
            f.seek(dd_offset)
            cli_rva, cli_size = struct.unpack("<II", f.read(8))
            return cli_rva != 0 and cli_size != 0
    except OSError:
        return False

for name in sorted(os.listdir(renode_dir)):
    if not name.lower().endswith(".dll"):
        continue
    if name == "N0120Peripherals.dll":
        continue
    full = os.path.join(renode_dir, name)
    if os.path.isfile(full) and is_managed_pe(full):
        print(full)
PY
)

TMP_OUT="$OUT_DIR/N0120Peripherals.$$.tmp.dll"
trap 'rm -f "$STAMP_TMP" "$TMP_OUT"' EXIT

if command -v csc >/dev/null 2>&1; then
    REF_ARGS=()
    for r in "${REFS[@]}"; do
        REF_ARGS+=("-r:$r")
    done
    csc -nologo -target:library -optimize+ -langversion:latest -out:"$TMP_OUT" "${REF_ARGS[@]}" "${SOURCES[@]}"
elif command -v mcs >/dev/null 2>&1; then
    REF_ARGS=()
    for r in "${REFS[@]}"; do
        case "$(basename "$r")" in
            mscorlib.dll|System.dll|System.Core.dll) continue ;;
        esac
        REF_ARGS+=("-r:$r")
    done
    mcs -target:library -optimize+ -out:"$TMP_OUT" "${REF_ARGS[@]}" "${SOURCES[@]}"
elif command -v dotnet >/dev/null 2>&1; then
    PROJ_DIR="$OUT_DIR/.dotnet_build_$$"
    mkdir -p "$PROJ_DIR"
    trap 'rm -rf "$STAMP_TMP" "$TMP_OUT" "$PROJ_DIR"' EXIT
    {
        echo '<Project Sdk="Microsoft.NET.Sdk">'
        echo '  <PropertyGroup>'
        echo '    <TargetFramework>netstandard2.0</TargetFramework>'
        echo '    <AssemblyName>N0120Peripherals</AssemblyName>'
        echo '    <EnableDefaultCompileItems>false</EnableDefaultCompileItems>'
        echo '    <Deterministic>true</Deterministic>'
        echo '    <LangVersion>latest</LangVersion>'
        echo '    <Nullable>disable</Nullable>'
        echo '  </PropertyGroup>'
        echo '  <ItemGroup>'
        for s in "${SOURCES[@]}"; do
            echo "    <Compile Include=\"$s\" />"
        done
        for r in "${REFS[@]}"; do
            b="$(basename "$r" .dll)"
            echo "    <Reference Include=\"$b\"><HintPath>$r</HintPath><Private>false</Private></Reference>"
        done
        echo '  </ItemGroup>'
        echo '</Project>'
    } > "$PROJ_DIR/N0120Peripherals.csproj"
    dotnet build "$PROJ_DIR/N0120Peripherals.csproj" -c Release -nologo -v q -o "$PROJ_DIR/out"
    cp -f "$PROJ_DIR/out/N0120Peripherals.dll" "$TMP_OUT"
else
    echo "ERROR: No C# compiler found on PATH (tried csc, mcs, dotnet). Install Mono (mcs) or .NET SDK." >&2
    exit 1
fi

mv -f "$TMP_OUT" "$OUT_DLL"
copy_to_renode_folder "$OUT_DLL" "$RENODE_DLL"
cp -f "$STAMP_TMP" "$STAMP_FILE"
echo "Built $OUT_DLL (copied into the Renode folder)"
