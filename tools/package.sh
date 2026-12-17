#!/bin/zsh
# Assemble and verify a standalone release. No upload or publication.
set -euo pipefail
cd "${0:A:h}/.."
[[ $(uname -m) == arm64 ]] || { echo "Build on Apple silicon." >&2; exit 1; }
tools/build_x264_drh.sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DOPENSSL_ROOT_DIR="$(brew --prefix openssl@3)"
cmake --build build --target Virtual-Wii-U

name="Virtual Wii U"
stage=$(mktemp -d "$PWD/build/package.XXXXXX")
trap 'rm -rf "$stage"' EXIT
app="$stage/$name.app"
bin="$app/Contents/MacOS/$name"
libs="$app/Contents/Frameworks"
licenses="$app/Contents/Resources/Licenses"
firmware="firmware/rtw8822b_fw.bin"
resources="$app/Contents/Resources"
mkdir -p "$resources/firmware" "$libs" "$licenses" "$app/Contents/MacOS" dist
# Explicit allowlist, so local console files and developer logs cannot enter the archive.
cp "build/$name.app/Contents/Info.plist" "$app/Contents/"
cp "build/$name.app/Contents/MacOS/$name" "$bin"
cp resources/AppIcon.icns "$app/Contents/Resources/"
cp "resources/$firmware" "$resources/$firmware"
cp resources/firmware/NOTICE.txt "$licenses/rtw8822b_fw.txt"
cp LICENSE "$licenses/Virtual-Wii-U.txt"
cp third_party/wfslib/LICENSE "$licenses/wfslib.txt"
cp build/x264-drh/COPYING "$licenses/x264.txt"
for dep in sdl2-compat sdl3 openssl@3; do
    cp "$(brew --prefix "$dep")/LICENSE.txt" "$licenses/$dep.txt"
done

# SDL2-compat resolves SDL3 at runtime relative to its own library.
cp -L "$(brew --prefix sdl3)/lib/libSDL3.dylib" "$libs/libSDL3.dylib"
for dep in ${(f)"$(otool -L "$bin" | awk 'NR > 1 && $1 !~ /^\/(usr\/lib|System)\// {print $1}')"}; do
    case "${dep:t}" in
        libSDL2*.dylib|libcrypto*.dylib) ;;
        *) echo "Unexpected library $dep" >&2; exit 1 ;;
    esac
    cp -L "$dep" "$libs/${dep:t}"
    install_name_tool -change "$dep" "@executable_path/../Frameworks/${dep:t}" "$bin"
done

identity=${SIGN_IDENTITY:--}
sign=(--force --sign "$identity")
if [[ $identity != - ]]; then sign+=(--timestamp --options runtime); fi
for lib in "$libs"/*.dylib; do
    chmod u+w "$lib"
    install_name_tool -id "@loader_path/${lib:t}" "$lib"
    codesign "${sign[@]}" "$lib"
done
for file in "$bin" "$libs"/*.dylib; do
    if otool -L "$file" | tail -n +2 | grep -Ev '^[[:space:]]+(/System/|/usr/lib/|@loader_path/|@executable_path/)'; then
        echo "Nonportable dependency in $file" >&2
        exit 1
    fi
done
codesign "${sign[@]}" --entitlements resources/Virtual-Wii-U.entitlements "$app"
codesign --verify --strict --deep --verbose=2 "$app"
version=$(plutil -extract CFBundleShortVersionString raw "$app/Contents/Info.plist")
archive="Virtual-Wii-U-$version-macOS-arm64.zip"
ditto -c -k --keepParent --norsrc "$app" "$stage/$archive"
# Verify the signed bundle and archived resource independently of the driver's development fallback.
cmp "resources/$firmware" "$resources/$firmware"
unzip -p "$stage/$archive" "$name.app/Contents/Resources/$firmware" | cmp "resources/$firmware" -
mv "$stage/$archive" dist/
rm -rf "dist/$name.app"
mv "$app" dist/
(cd dist && shasum -a 256 "$archive" >"$archive.sha256")
echo "Created dist/$archive"
