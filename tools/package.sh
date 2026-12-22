#!/bin/bash
# Assemble and verify a standalone release from an existing Release build in build/. No upload or publication.
#   macOS (Apple silicon, build-mac/): dist/Virtual-Wii-U-<version>-macOS-arm64.zip
#   Linux (Ubuntu): dist/Virtual-Wii-U-<version>-Linux-x86_64.AppImage
#   Windows (MSYS2 CLANG64 shell): dist/Virtual-Wii-U-<version>-Windows-x86_64.zip (a folder to unzip anywhere)
# Only an explicit list of files goes in, so local console files, keys and logs cannot enter an archive. Each
# bundled library brings its licence text from its system package.
set -euo pipefail
cd "$(dirname "$0")/.."
version=$(sed -n 's/^project(Virtual-Wii-U VERSION \([0-9.]*\).*/\1/p' CMakeLists.txt)
[ -n "$version" ] || { echo "No version in CMakeLists.txt" >&2; exit 1; }
mkdir -p dist
build=build
if [[ $(uname -s) == Darwin ]]; then build=build-mac; fi
grep -q '^CMAKE_BUILD_TYPE:STRING=Release$' "$build/CMakeCache.txt" || { echo "Configure Release first" >&2; exit 1; }
grep -q -- '-DVIRTUAL_WII_U_X264_DRH' "$build/build.ninja" || { echo "Reconfigure with the GamePad encoder" >&2; exit 1; }
stage=$(mktemp -d "$PWD/build/package.XXXXXX")
trap 'rm -rf "$stage"' EXIT

licences() {   # $1: directory to fill
    mkdir -p "$1"
    cp LICENSE "$1/Virtual-Wii-U.txt"
    cp third_party/wfslib/LICENSE "$1/wfslib.txt"
    cp build/x264-drh/COPYING "$1/x264.txt"
    cp resources/firmware/NOTICE.txt "$1/rtw8822b_fw.txt"
    [ -f third_party/xbyak/COPYRIGHT ] && cp third_party/xbyak/COPYRIGHT "$1/xbyak.txt"
    return 0
}

case "$(uname -s)" in
Darwin)
    [ "$(uname -m)" = arm64 ] || exit 1
    name="Virtual Wii U"
    app="$stage/$name.app"
    bin="$app/Contents/MacOS/$name"
    res="$app/Contents/Resources"
    lib="$app/Contents/Frameworks"
    mkdir -p "$res/firmware" "$res/vulkan/icd.d" "$lib" "$app/Contents/MacOS"
    cp "$build/virtual-wii-u" "$bin"
    [ -f resources/AppIcon.icns ] && cp resources/AppIcon.icns "$res/"
    cp resources/firmware/rtw8822b_fw.bin "$res/firmware/"
    licences "$res/Licenses"
    minimum=$(vtool -show-build "$bin" | awk '/minos/ {print $2;exit}')
    test -n "$minimum"
    sed -e 's/${MACOSX_BUNDLE_EXECUTABLE_NAME}/Virtual Wii U/g' \
        -e "s/\${PROJECT_VERSION}/$version/g" -e "s/\${CMAKE_OSX_DEPLOYMENT_TARGET}/$minimum/g" \
        resources/Info.plist.in > "$app/Contents/Info.plist"
    plutil -lint "$app/Contents/Info.plist"
    mvk=$(brew --prefix molten-vk)
    cp -L "$mvk/lib/libMoltenVK.dylib" "$lib/"
    sed 's|../../../lib/libMoltenVK.dylib|../../../Frameworks/libMoltenVK.dylib|' \
        "$mvk/etc/vulkan/icd.d/MoltenVK_icd.json" > "$res/vulkan/icd.d/MoltenVK_icd.json"
    macdeployqt "$app" -no-strip -no-codesign -verbose=1
    python3 tools/verify_macos.py "$app"
    for item in "$app"/Contents/PlugIns/*/*.dylib "$lib"/*.dylib "$lib"/*.framework; do
        codesign --force --sign - "$item"
    done
    codesign --force --sign - --entitlements resources/Virtual-Wii-U.entitlements "$app"
    codesign --verify --deep --strict "$app"
    out="Virtual-Wii-U-$version-macOS-arm64.zip"
    ditto -c -k --keepParent --norsrc "$app" "$stage/$out"
    ditto -x -k "$stage/$out" "$stage/unpacked"
    extracted="$stage/unpacked/$name.app"
    codesign --verify --deep --strict "$extracted"
    # Headless checks miss a missing Qt Vulkan loader. Use the real Cocoa
    # window initialization without displaying a window or opening a profile.
    (cd "$stage/unpacked" && env -i HOME="$stage" PATH=/usr/bin:/bin "$extracted/Contents/MacOS/$name" --test-window)
    for test in --test-jit --test-arm-jit; do
        (cd "$stage/unpacked" && env -i HOME="$stage" PATH=/usr/bin:/bin "$extracted/Contents/MacOS/$name" "$test" 1000 >/dev/null)
    done
    mv "$stage/$out" dist/
    (cd dist && shasum -a 256 "$out" >"$out.sha256")
    echo "Created dist/$out"
    ;;
Linux)
    bin=build/virtual-wii-u
    [ -x "$bin" ] || { echo "Build first: $bin" >&2; exit 1; }
    tools="$PWD/build/package-tools"
    mkdir -p "$tools"
    fetch() { [ -x "$tools/$1" ] || { curl -fsSL -o "$tools/$1" "$2" && chmod +x "$tools/$1"; }; }
    fetch linuxdeploy https://github.com/linuxdeploy/linuxdeploy/releases/download/continuous/linuxdeploy-x86_64.AppImage
    fetch linuxdeploy-plugin-qt https://github.com/linuxdeploy/linuxdeploy-plugin-qt/releases/download/continuous/linuxdeploy-plugin-qt-x86_64.AppImage
    export APPIMAGE_EXTRACT_AND_RUN=1 PATH="$tools:$PATH"
    app="$stage/AppDir"
    mkdir -p "$app/usr/bin/firmware" "$app/usr/share/applications" "$app/usr/share/icons/hicolor/512x512/apps"
    cp "$bin" "$app/usr/bin/virtual-wii-u"
    cp resources/firmware/rtw8822b_fw.bin "$app/usr/bin/firmware/"
    [ -f resources/AppIcon-512.png ] && cp resources/AppIcon-512.png "$app/usr/share/icons/hicolor/512x512/apps/virtual-wii-u.png"
    cat > "$app/usr/share/applications/virtual-wii-u.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Virtual Wii U
Comment=Wii U emulator
Exec=virtual-wii-u
Icon=virtual-wii-u
Categories=Game;Emulator;
EOF
    plugin=()
    if ldd "$bin" | grep -q libQt6; then
        plugin=(--plugin qt)
        export QMAKE=$(command -v qmake6 || echo /usr/lib/qt6/bin/qmake)
        # Both of Qt's desktop platforms: Wayland (qt6-wayland) as well as X11, whose plugin loads libxcb-cursor
        # at run time (linuxdeploy cannot see that).
        export EXTRA_PLATFORM_PLUGINS="libqwayland.so"
        plugin+=(--library "$(/sbin/ldconfig -p | awk '/libxcb-cursor\.so\.0 / {p = $NF} END {print p}')")
    fi
    (cd "$stage" && linuxdeploy --appdir AppDir --executable AppDir/usr/bin/virtual-wii-u \
        --desktop-file AppDir/usr/share/applications/virtual-wii-u.desktop \
        --icon-file AppDir/usr/share/icons/hicolor/512x512/apps/virtual-wii-u.png "${plugin[@]}" >linuxdeploy.log 2>&1) \
        || { tail -30 "$stage/linuxdeploy.log"; exit 1; }
    # Licences: ours, then each bundled library's package's copyright file.
    lic="$app/usr/share/licenses/virtual-wii-u"
    licences "$lic"
    for so in "$app"/usr/lib/*.so*; do
        pkg=$(dpkg -S "$(basename "$so")" 2>/dev/null | head -1 | cut -d: -f1) || true
        [ -n "$pkg" ] && [ -f "/usr/share/doc/$pkg/copyright" ] && cp "/usr/share/doc/$pkg/copyright" "$lic/$pkg.txt"
    done
    "$app/usr/bin/virtual-wii-u" --test-jit 1000 >/dev/null
    if [ ${#plugin[@]} -gt 0 ]; then   # a window needs one of the two platforms
        for p in libqwayland.so libqxcb.so; do
            [ -f "$app/usr/plugins/platforms/$p" ] || { echo "package.sh: $p is not in the AppImage" >&2; exit 1; }
        done
        [ -n "$(ls "$app"/usr/lib/libxcb-cursor.so* 2>/dev/null)" ] || { echo "package.sh: libxcb-cursor is not in the AppImage" >&2; exit 1; }
    fi
    "$app/usr/bin/virtual-wii-u" --test-arm-jit 1000 >/dev/null
    out="Virtual-Wii-U-$version-Linux-x86_64.AppImage"
    (cd "$stage" && OUTPUT="$out" linuxdeploy --appdir AppDir --output appimage >>linuxdeploy.log 2>&1) \
        || { tail -30 "$stage/linuxdeploy.log"; exit 1; }
    mv "$stage/$out" dist/
    "dist/$out" --appimage-extract-and-run --test-jit 1000 >/dev/null
    (cd dist && sha256sum "$out" >"$out.sha256")
    echo "Created dist/$out"
    ;;
MINGW*|MSYS*)
    bin=build/virtual-wii-u.exe
    [ -x "$bin" ] || { echo "Build first: $bin" >&2; exit 1; }
    dir="$stage/Virtual Wii U"
    mkdir -p "$dir/firmware"
    cp "$bin" "$dir/Virtual Wii U.exe"
    cp build/GamePadAdapter.exe "$dir/"
    cp resources/firmware/rtw8822b_fw.bin "$dir/firmware/"
    # Qt's plugins and libraries, if it is a Qt build.
    if ldd "$bin" | grep -qi qt6; then
        deploy=$(command -v windeployqt6 || command -v windeployqt-qt6 || command -v windeployqt || true)
        [ -n "$deploy" ] || { echo "windeployqt not found (pacman -S mingw-w64-clang-x86_64-qt6-tools)" >&2; exit 1; }
        "$deploy" --release --no-translations --no-system-d3d-compiler --no-opengl-sw "$dir/Virtual Wii U.exe" >/dev/null
    fi
    # Every DLL it needs from the CLANG64 environment (not Windows' own), recursively.
    for i in 1 2 3; do
        for f in "$dir"/*.exe "$dir"/*.dll; do
            [ -f "$f" ] || continue
            ldd "$f" | awk '/=> \/clang64\// {print $3}'
        done | sort -u | while read -r dll; do [ -f "$dir/$(basename "$dll")" ] || cp "$dll" "$dir/"; done
    done
    lic="$dir/Licenses"
    licences "$lic"
    for dll in "$dir"/*.dll; do
        pkg=$(pacman -Qqo "/clang64/bin/$(basename "$dll")" 2>/dev/null | head -1) || true
        [ -n "$pkg" ] || continue
        short=${pkg#mingw-w64-clang-x86_64-}
        for l in /clang64/share/licenses/"$short"/*; do [ -f "$l" ] && cp "$l" "$lic/$short-$(basename "$l").txt"; done
    done
    # Run from the folder alone, without MSYS2 on PATH, to prove nothing is missing.
    (cd "$dir" && PATH=/c/Windows/System32:/c/Windows ./"Virtual Wii U.exe" --test-jit 1000 >/dev/null)
    (cd "$dir" && PATH=/c/Windows/System32:/c/Windows ./"Virtual Wii U.exe" --test-arm-jit 1000 >/dev/null)
    out="Virtual-Wii-U-$version-Windows-x86_64.zip"
    (cd "$stage" && powershell -NoProfile -Command "Compress-Archive -Path 'Virtual Wii U' -DestinationPath '$out'")
    mv "$stage/$out" dist/
    (cd dist && sha256sum "$out" | sed "s/ \*/  /" >"$out.sha256")
    echo "Created dist/$out"
    ;;
*)
    echo "macOS, Linux or Windows (MSYS2) only" >&2; exit 1 ;;
esac
