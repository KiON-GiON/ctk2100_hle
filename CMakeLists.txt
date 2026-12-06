cmake_minimum_required(VERSION 3.16)
project(ctk2100_hle C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

if(MSVC)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
endif()

find_package(Python3 COMPONENTS Interpreter QUIET)

if(NOT UNICORN_DIR AND Python3_Interpreter_FOUND)
    execute_process(
        COMMAND "${Python3_EXECUTABLE}" -c "import unicorn, os; print(os.path.dirname(unicorn.__file__), end='')"
        OUTPUT_VARIABLE _PY_UNICORN_DIR
        RESULT_VARIABLE _PY_UC_RES
        ERROR_QUIET
    )
    if(_PY_UC_RES EQUAL 0 AND EXISTS "${_PY_UNICORN_DIR}/include/unicorn/unicorn.h")
        set(UNICORN_DIR "${_PY_UNICORN_DIR}")
    endif()
endif()

find_path(UNICORN_INCLUDE_DIR NAMES unicorn/unicorn.h HINTS "${UNICORN_DIR}/include" PATH_SUFFIXES include)
find_library(UNICORN_LIBRARY NAMES unicorn libunicorn HINTS "${UNICORN_DIR}/lib" "${UNICORN_DIR}" PATH_SUFFIXES lib)

if(NOT UNICORN_INCLUDE_DIR)
    message(FATAL_ERROR "Unicorn headers not found. Pass -DUNICORN_DIR=<path_to_unicorn>.")
endif()

set(UNICORN_LINK_LIB "${UNICORN_LIBRARY}")

if(WIN32)
    find_file(UNICORN_DLL NAMES unicorn.dll HINTS "${UNICORN_DIR}/lib" "${UNICORN_DIR}" NO_DEFAULT_PATH)
    if(UNICORN_DLL)
        set(_NEED_IMPORT_LIB FALSE)
        if(NOT UNICORN_LIBRARY)
            set(_NEED_IMPORT_LIB TRUE)
        else()
            file(SIZE "${UNICORN_LIBRARY}" _UC_LIB_SIZE)
            if(_UC_LIB_SIZE GREATER 1048576)
                set(_NEED_IMPORT_LIB TRUE)
            endif()
        endif()

        if(_NEED_IMPORT_LIB)
            if(MINGW)
                set(UNICORN_LINK_LIB "${UNICORN_DLL}")
            elseif(MSVC)
                set(_UC_DEF "${CMAKE_CURRENT_BINARY_DIR}/unicorn_dll.def")
                set(_UC_IMPLIB "${CMAKE_CURRENT_BINARY_DIR}/unicorn_dll.lib")
                if(NOT EXISTS "${_UC_IMPLIB}" OR "${UNICORN_DLL}" IS_NEWER_THAN "${_UC_IMPLIB}")
                    if(Python3_Interpreter_FOUND)
                        execute_process(
                            COMMAND "${Python3_EXECUTABLE}" -c "import struct,sys; d=open(sys.argv[1],'rb').read(); pe=struct.unpack_from('<I',d,0x3C)[0]; nsec=struct.unpack_from('<H',d,pe+6)[0]; optsz=struct.unpack_from('<H',d,pe+20)[0]; opt=pe+24; mag=struct.unpack_from('<H',d,opt)[0]; erva=struct.unpack_from('<I',d,opt+(112 if mag==0x20B else 96))[0]; secs=[struct.unpack_from('<4I',d,opt+optsz+i*40+8) for i in range(nsec)]; off=lambda r:next(ra+(r-va) for vs,va,rs,ra in secs if va<=r<va+max(vs,rs)); eo=off(erva); nn,nr=struct.unpack_from('<I4xI',d,eo+24); no=off(nr); names=[d[off(struct.unpack_from('<I',d,no+i*4)[0]):].split(b'\\0',1)[0].decode('ascii') for i in range(nn)]; open(sys.argv[2],'w').write('LIBRARY unicorn.dll\\nEXPORTS\\n'+'\\n'.join(names)+'\\n')" "${UNICORN_DLL}" "${_UC_DEF}"
                            RESULT_VARIABLE _DEF_RES
                        )
                        if(NOT _DEF_RES EQUAL 0)
                            message(FATAL_ERROR "Failed to extract exports from ${UNICORN_DLL}")
                        endif()
                    else()
                        get_filename_component(_MSVC_BIN "${CMAKE_C_COMPILER}" DIRECTORY)
                        find_program(MSVC_DUMPBIN NAMES dumpbin HINTS "${_MSVC_BIN}")
                        execute_process(
                            COMMAND "${MSVC_DUMPBIN}" /nologo /exports "${UNICORN_DLL}"
                            OUTPUT_VARIABLE _DB_OUT
                            RESULT_VARIABLE _DB_RES
                        )
                        if(NOT _DB_RES EQUAL 0)
                            message(FATAL_ERROR "dumpbin failed on ${UNICORN_DLL}")
                        endif()
                        string(REGEX MATCHALL "uc_[A-Za-z0-9_]+" _UC_EXPORTS "${_DB_OUT}")
                        list(REMOVE_DUPLICATES _UC_EXPORTS)
                        string(REPLACE ";" "\n" _UC_EXPORTS_NL "${_UC_EXPORTS}")
                        file(WRITE "${_UC_DEF}" "LIBRARY unicorn.dll\nEXPORTS\n${_UC_EXPORTS_NL}\n")
                    endif()

                    get_filename_component(_MSVC_BIN "${CMAKE_C_COMPILER}" DIRECTORY)
                    find_program(MSVC_LIB_EXE NAMES lib HINTS "${_MSVC_BIN}")
                    if(NOT MSVC_LIB_EXE)
                        message(FATAL_ERROR "MSVC lib.exe not found")
                    endif()
                    if(CMAKE_SIZEOF_VOID_P EQUAL 8)
                        set(_MSVC_MACH "X64")
                    else()
                        set(_MSVC_MACH "X86")
                    endif()
                    execute_process(
                        COMMAND "${MSVC_LIB_EXE}" /nologo "/MACHINE:${_MSVC_MACH}" "/DEF:${_UC_DEF}" "/OUT:${_UC_IMPLIB}"
                        RESULT_VARIABLE _LIB_RES
                    )
                    if(NOT _LIB_RES EQUAL 0)
                        message(FATAL_ERROR "lib.exe failed to generate ${_UC_IMPLIB}")
                    endif()
                endif()
                set(UNICORN_LINK_LIB "${_UC_IMPLIB}")
            endif()
        endif()
    endif()
endif()

if(NOT UNICORN_LINK_LIB)
    message(FATAL_ERROR "Unicorn library not found. Pass -DUNICORN_DIR=<path_to_unicorn>.")
endif()

message(STATUS "Unicorn include: ${UNICORN_INCLUDE_DIR}")
message(STATUS "Unicorn library: ${UNICORN_LINK_LIB}")

add_library(ctk_emu STATIC src/ctk_emu.c)
target_include_directories(ctk_emu PUBLIC "${UNICORN_INCLUDE_DIR}" src)
target_link_libraries(ctk_emu PUBLIC "${UNICORN_LINK_LIB}")
if(NOT WIN32)
    target_link_libraries(ctk_emu PUBLIC m)
endif()

add_executable(ctk2100_dump_midi src/ctk2100_dump_midi.c)
target_link_libraries(ctk2100_dump_midi PRIVATE ctk_emu)

add_executable(ctk2100_midi_player src/ctk2100_midi_player.c)
target_link_libraries(ctk2100_midi_player PRIVATE ctk_emu)

if(WIN32)
    find_file(UNICORN_DLL NAMES unicorn.dll HINTS "${UNICORN_DIR}/lib" "${UNICORN_DIR}" NO_DEFAULT_PATH)
    if(UNICORN_DLL)
        foreach(tgt ctk2100_dump_midi ctk2100_midi_player)
            add_custom_command(TARGET ${tgt} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different "${UNICORN_DLL}" "$<TARGET_FILE_DIR:${tgt}>"
            )
        endforeach()
    endif()
endif()