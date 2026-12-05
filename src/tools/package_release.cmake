# Assembles the release folder (Windows or Linux, by what the runtime build made): what a player downloads. It contains
# no game code; the setup tool builds the game module from the player's own copy.
#
#   cmake -DBUILD=<runtime build dir> -DRECOMP=<dt_recomp build dir> -DLLVM=<LLVM install dir> -DOUT=<folder>
#         -DSOURCE=<repository root> -P src/tools/package_release.cmake
#
# LLVM: an LLVM install for the platform (Windows: bin/clang-cl.exe, bin/lld-link.exe; Linux: bin/clang, bin/ld.lld,
# copied as real files, the release tarball has them as symlinks), and lib/clang/<version>/include.
#
# Layout (Linux: the same names without .exe, plus dt-port.png for the desktop entries):
#   dt_port.exe, DevilsThirdSetup.exe, README.md, LICENSE, NOTICE.md
#   tools/dt_recomp.exe, tools/sdk/ (ppc_context.h, module_abi.h, dt_module.cpp, hooks.txt)
#   tools/llvm/bin/clang-cl.exe, tools/llvm/bin/lld-link.exe, tools/llvm/lib/clang/<version>/include/
#   licenses/
foreach(v BUILD RECOMP LLVM OUT SOURCE)
    if(NOT DEFINED ${v})
        message(FATAL_ERROR "package_release.cmake: -D${v}=... is required")
    endif()
endforeach()

file(REMOVE_RECURSE "${OUT}")
file(MAKE_DIRECTORY "${OUT}/tools/sdk" "${OUT}/tools/llvm/bin" "${OUT}/licenses")

if(EXISTS "${BUILD}/dt_port.exe")
    set(exe ".exe")
    set(tools clang-cl.exe lld-link.exe)
else()
    set(exe "")
    set(tools clang ld.lld)
endif()
file(COPY "${BUILD}/dt_port${exe}" "${BUILD}/DevilsThirdSetup${exe}" DESTINATION "${OUT}")
if(NOT exe)
    file(COPY "${SOURCE}/src/runtime/assets/dt-port.png" DESTINATION "${OUT}")
endif()
foreach(f LICENSE NOTICE.md README.md)
    if(EXISTS "${SOURCE}/${f}")
        file(COPY "${SOURCE}/${f}" DESTINATION "${OUT}")
    endif()
endforeach()
file(COPY "${RECOMP}/dt_recomp${exe}" DESTINATION "${OUT}/tools")
file(GLOB sdk "${BUILD}/sdk/*")
file(COPY ${sdk} DESTINATION "${OUT}/tools/sdk")

# The compiler and linker, and clang's own headers (the module uses only <stdint.h> and <stddef.h>, no system SDK).
foreach(tool ${tools})
    # (the file behind any symlink, under the tool's own name: clang and lld pick their mode from the name)
    get_filename_component(real "${LLVM}/bin/${tool}" REALPATH)
    file(COPY_FILE "${real}" "${OUT}/tools/llvm/bin/${tool}")
    if(NOT exe)
        file(CHMOD "${OUT}/tools/llvm/bin/${tool}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ
             GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
    endif()
endforeach()
file(GLOB clang_versions LIST_DIRECTORIES true "${LLVM}/lib/clang/*")
list(GET clang_versions 0 clang_version_dir)
get_filename_component(clang_version "${clang_version_dir}" NAME)
file(COPY "${clang_version_dir}/include" DESTINATION "${OUT}/tools/llvm/lib/clang/${clang_version}")

# Licenses of everything shipped (NOTICE.md lists them).
set(deps "${BUILD}/_deps")
function(license name)
    foreach(candidate ${ARGN})
        if(EXISTS "${candidate}")
            file(COPY_FILE "${candidate}" "${OUT}/licenses/${name}.txt")
            return()
        endif()
    endforeach()
    message(WARNING "no license file found for ${name}")
endfunction()
license(dt-port "${SOURCE}/LICENSE")
license(XenonRecomp "${SOURCE}/src/recomp/LICENSE.XenonRecomp")
license(SDL3 "${deps}/sdl3-src/LICENSE.txt")
license(zlib "${deps}/zlib-src/LICENSE")
license(imgui "${deps}/imgui-src/LICENSE.txt")
license(Roboto "${SOURCE}/src/tools/licenses/Apache-2.0.txt")
license(addrlib "${deps}/addrlib-src/LICENSE" "${deps}/addrlib-src/LICENSE.txt")
license(Vulkan-Headers "${deps}/vulkanheaders-src/LICENSE.md")
license(volk "${deps}/volk-src/LICENSE.md")
license(zstd "${deps}/zstd-src/LICENSE")
license(ZArchive "${deps}/zarchive-src/LICENSE")
license(LLVM "${LLVM}/LICENSE.TXT" "${LLVM}/share/doc/LICENSE.TXT" "${SOURCE}/src/tools/licenses/LLVM-LICENSE.txt")
message(STATUS "release folder: ${OUT}")
