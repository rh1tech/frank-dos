# frank-dos: XJ_SRC_HASH, a hash of what decides the code src/xjit makes,
# so a .FRK sidecar (xj_frk.inc) is used only by a build of the same
# translator as the host runner's that made it. CMake runs again when
# one of these changes.
set(_xj_dir ${CMAKE_CURRENT_LIST_DIR})
set(_xj_files ${_xj_dir}/xjit.inc ${_xj_dir}/xj_gen.inc ${_xj_dir}/xj_emit.h ${_xj_dir}/xj_decode.h ${_xj_dir}/xj_abi.h)
# (xj_frk.inc not: how the board keeps the blocks; the file's format is FRK_ABI's)
set(_xj_all "")
foreach(_f ${_xj_files})
    file(READ ${_f} _c)
    string(APPEND _xj_all "${_c}")
endforeach()
string(MD5 _xj_md5 "${_xj_all}")
string(SUBSTRING ${_xj_md5} 0 8 _xj_md5)
set(XJ_SRC_HASH 0x${_xj_md5}u)
if(XJ_HASH_FORCE)       # (a change that makes the same code, tried with the sidecars there are)
    set(XJ_SRC_HASH ${XJ_HASH_FORCE})
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_xj_files})
message(STATUS "frank-dos: xjit's source hash ${XJ_SRC_HASH}")
