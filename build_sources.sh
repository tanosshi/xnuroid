# The loader's source list and its incremental compile, shared by build_cli.sh and build_apk.sh.
SRCS=(src/loader/android_loader.cpp src/loader/armv7.cpp src/loader/apple_string.cpp
      src/gfx/gles_backend.cpp src/gfx/msl_glsl.cpp src/gfx/ttf.cpp src/gfx/cff.cpp
      src/platform/audio_unit.cpp src/platform/haptics.cpp src/loader/darwin_pthread.cpp src/loader/darwin_dylib.cpp
      src/app/app_runtime.cpp src/app/app_foundation.cpp src/app/app_foundation2.cpp src/app/app_number_format.cpp
      src/app/app_bundle.cpp src/app/app_plist.cpp src/app/app_crypto.cpp src/app/app_darwin.cpp
      src/app/app_uikit.cpp src/app/app_control.cpp src/app/app_scroll.cpp src/app/app_table.cpp
      src/app/app_bars.cpp src/app/app_widgets.cpp src/app/app_motion.cpp src/app/app_autolayout.cpp src/app/app_nib.cpp
      src/app/app_nib_archive.cpp src/app/app_metal.cpp src/app/app_dispatch_block.cpp src/app/app_armv7.cpp src/app/app_armv7_system.cpp src/app/app_armv7_graphics.cpp src/app/app_armv7_values.cpp src/app/app_armv7_variadic.cpp src/app/app_calculate.cpp src/app/app_system_apps.cpp src/app/app_rotation.cpp
      src/app/app_font.cpp src/app/app_attrstring.cpp src/app/app_text.cpp src/app/app_cg.cpp src/app/app_car.cpp src/app/app_animation.cpp
      src/app/app_scenekit.cpp src/app/app_scene.cpp src/app/app_scene_archive.cpp src/app/app_scene_gl.cpp
      src/app/app_gl.cpp src/app/app_audio.cpp src/app/app_av.cpp src/app/app_misc.cpp src/app/app_patches.cpp
      src/app/app_swift_synth.cpp src/app/app_swift_foundation.cpp src/app/app_swift_combine.cpp src/app/app_swift_codable.cpp
      src/app/app_main.cpp)
ASMS=(src/loader/trampolines.s src/app/app_msgsend.s)
INCLUDES=(-Isrc/loader -Isrc/objc -Isrc/gfx -Isrc/platform -Isrc/app -Isrc)

build_unit() {
  local o="build/$1_$(basename "$2" .cpp).o" opt=()
  [ "$2" = src/loader/armv7.cpp ] && opt=(-O2)   # the interpreter's own loop
  "$CXX" "${@:3}" "${opt[@]}" -MMD -MF "${o%.o}.d" -c "$2" -o "$o.tmp" && mv -f "$o.tmp" "$o"
}

# compile_sources <prefix>: compiles SRCS and ASMS with CFLAGS/ASFLAGS into build/<prefix>_*.o and lists them in OBJS.
# One compiler per unit: a single invocation for all of them ran the host out of memory. Units build concurrently
# (JOBS bounds the peak) and only when they, a header they include or the flags changed.
compile_sources() {
  local prefix=$1 s o stamp="build/$1_flags.txt" stale=()
  [ "$(cat "$stamp" 2>/dev/null)" = "$CXX ${CFLAGS[*]}" ] || printf '%s\n' "$CXX ${CFLAGS[*]}" > "$stamp"
  OBJS=()
  for s in "${SRCS[@]}"; do
    o="build/${prefix}_$(basename "$s" .cpp).o"
    OBJS+=("$o")
    if [ ! -f "$o" ] || [ ! -f "${o%.o}.d" ] || [ "$stamp" -nt "$o" ] \
       || [ -n "$(find "$s" $(sed -e 's/^[^:]*: //' -e 's/\\$//' "${o%.o}.d" | tr '\\' '/') -newer "$o" -print -quit 2>/dev/null)" ]; then
      stale+=("$s")
    fi
  done
  export -f build_unit
  export CXX
  if [ ${#stale[@]} -gt 0 ]; then
    printf '%s\0' "${stale[@]}" | xargs -0 -P "${JOBS:-4}" -I{} bash -c 'build_unit "$@"' _ "$prefix" {} "${CFLAGS[@]}"
  fi
  for s in "${ASMS[@]}"; do
    o="build/${prefix}_$(basename "$s" .s).o"
    "$CC" "${ASFLAGS[@]}" -c "$s" -o "$o"
    OBJS+=("$o")
  done
  # Assets.car renditions are LZFSE-compressed
  for s in lzfse_decode lzfse_decode_base lzvn_decode_base lzfse_fse; do
    o="build/lzfse_$s.o"
    [ "$o" -nt "src/third_party/lzfse/$s.c" ] || "$CC" ${TARGET:-} -c -O2 -fPIC -Isrc/third_party/lzfse "src/third_party/lzfse/$s.c" -o "$o"
    OBJS+=("$o")
  done
}
