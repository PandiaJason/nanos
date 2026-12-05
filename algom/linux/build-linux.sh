#!/bin/sh
set -eu
script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
bridge_dir=$(dirname "$script_dir")
out_dir=${1:-"$script_dir/dist/ALGOm"}

if [ -e "$out_dir" ]; then
  printf 'Output already exists: %s\nChoose a different output path.\n' "$out_dir" >&2
  exit 1
fi

if ! pkg-config --exists gtk+-3.0 libcurl; then
  printf 'Missing Linux desktop build dependencies (gtk+-3.0 and libcurl).\n' >&2
  printf 'On Ubuntu/Debian: sudo apt install build-essential pkg-config libgtk-3-dev libcurl4-openssl-dev\n' >&2
  exit 1
fi

export RUSTFLAGS="${RUSTFLAGS:-} -C link-arg=-Wl,-rpath,\$ORIGIN"
cargo_target=${CARGO_TARGET_DIR:-"$bridge_dir/target"}
# Newer Cargo versions place build scripts under target/release/build/<pkg>/<hash>/out;
# llama-cpp-sys-2 hard-links dynamic libs to <OUT_DIR>/../../../deps, which points at target/release/build/deps.
mkdir -p "$cargo_target/release/deps" "$cargo_target/release/build/deps"
cargo build --release --manifest-path "$bridge_dir/Cargo.toml" --features portable-desktop

mkdir -p "$out_dir"
cp "$cargo_target/release/algo-nanos-bridge" "$out_dir/algo-nanos-bridge"
cp "$bridge_dir/assets/ALGOm.png" "$out_dir/ALGOm.png"
chmod 755 "$out_dir/algo-nanos-bridge"

# Copy shared llama/ggml libraries (including .so.0 symlinks) and dynamic CPU/Vulkan backends
for dir in "$cargo_target/release" "$cargo_target/release/build"; do
  for lib in "$dir"/*.so*; do
    if [ -e "$lib" ]; then
      cp -a "$lib" "$out_dir/"
    fi
  done
done
for llama_out in $(find "$cargo_target/release/build" -maxdepth 4 -type d -path "*llama-cpp-sys-2*" -name out 2>/dev/null); do
  for sub in lib lib64 backends; do
    if [ -d "$llama_out/$sub" ]; then
      for lib in "$llama_out/$sub"/*.so*; do
        if [ -e "$lib" ]; then
          cp -a "$lib" "$out_dir/"
        fi
      done
    fi
  done
done
if [ ! -e "$out_dir/libggml-vulkan.so" ] || [ ! -e "$out_dir/libggml-cpu-haswell.so" ]; then
  printf 'Expected dynamic CPU/Vulkan backend libraries were not copied into %s\n' "$out_dir" >&2
  exit 1
fi

cc -O2 -Wall -Wextra \
  "$script_dir/ALGOm.c" \
  $(pkg-config --cflags --libs gtk+-3.0 libcurl) \
  -o "$out_dir/ALGOm"
chmod 755 "$out_dir/ALGOm"

cat > "$out_dir/ALGOm.desktop" <<DESKTOP
[Desktop Entry]
Type=Application
Name=ALGO(m)
Comment=Your local AI model runner for ALGO(n)
Exec=$out_dir/ALGOm
Icon=$out_dir/ALGOm.png
Terminal=false
Categories=Development;Education;
DESKTOP

printf 'Built %s/ALGOm\n' "$out_dir"
