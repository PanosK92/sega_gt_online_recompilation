find_package(Python3 REQUIRED COMPONENTS Interpreter)

# The AIX header check at 0x19c3a0 compares three words of "(c)CRI".
# Capstone 4 decodes 66 F3 A7 as REPE CMPSD, rejecting valid menu music.
execute_process(
    COMMAND "${Python3_EXECUTABLE}" -B -c [[
import capstone
import sys

decoder = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
instruction = next(decoder.disasm(bytes.fromhex("66 f3 a7"), 0))
sys.exit(instruction.mnemonic != "repe cmpsw")
]]
    RESULT_VARIABLE _aix_decode_status
)
if(NOT _aix_decode_status EQUAL 0)
    message(FATAL_ERROR
        "The x86 translator needs Capstone with correct REPE CMPSW decoding for menu music. "
        "Run \"${Python3_EXECUTABLE}\" -m pip install capstone==5.0.7 and reconfigure.")
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../../tools/x86/translate.py")
    set(_default_x86_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../../tools/x86")
else()
    set(_default_x86_dir "${CMAKE_CURRENT_SOURCE_DIR}/tools/x86")
endif()
set(RECOMPILATIONS_X86_DIR "${_default_x86_dir}" CACHE PATH
    "x86-32 translator and CPU runtime directory")
set(x86 "${RECOMPILATIONS_X86_DIR}")
if(NOT EXISTS "${x86}/translate.py")
    message(FATAL_ERROR "x86 translator missing at '${x86}': set RECOMPILATIONS_X86_DIR to the tools/x86 directory")
endif()
set(SGT_XBE "${CMAKE_CURRENT_SOURCE_DIR}/original/default.xbe" CACHE FILEPATH
    "Path to your legally owned European Sega GT Online default.xbe")
set(xbe "${SGT_XBE}")
if(NOT EXISTS "${xbe}")
    message(FATAL_ERROR
        "Missing European Sega GT Online executable at '${xbe}'.\n"
        "Extract default.xbe from your own European Xbox ISO with:\n"
        "  python tools/extract_xbe.py <path-to-european-sega-gt-online.iso>\n"
        "or pass -DSGT_XBE=<path-to-default.xbe> to CMake.")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${xbe}")
set(identity "612a55b9a7ed8e5c06490562f423dfafc19956ec4978be0a67d3c9dd18f0f237")
file(SHA256 "${xbe}" _actual_xbe_sha256)
if(NOT _actual_xbe_sha256 STREQUAL "${identity}")
    execute_process(
        COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tools/extract_xbe.py" --verify "${xbe}"
        RESULT_VARIABLE _xbe_verify_rc
        ERROR_VARIABLE _xbe_verify_err
    )
    if(NOT _xbe_verify_rc EQUAL 0)
        message(FATAL_ERROR "Expected the supported European default.xbe (SHA-256 ${_actual_xbe_sha256}). ${_xbe_verify_err}")
    endif()
endif()
set(seed_file src/xbox/seeds.txt)
set(last_chunk 63)
set(generated "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(pages "${generated}/code_pages.cpp")
foreach(i RANGE 0 ${last_chunk})
    string(CONCAT padded "00" "${i}")
    string(LENGTH "${padded}" length)
    math(EXPR start "${length} - 3")
    string(SUBSTRING "${padded}" ${start} 3 padded)
    list(APPEND pages "${generated}/code_${padded}.cpp")
endforeach()
set(missing_seeds "${CMAKE_CURRENT_SOURCE_DIR}/../binaries/cache/missing_seeds.txt")
file(GLOB observed_seeds CONFIGURE_DEPENDS "${missing_seeds}" "${CMAKE_CURRENT_SOURCE_DIR}/../binaries/missing_seeds.txt")
add_custom_command(OUTPUT "${generated}/translation.stamp"
    BYPRODUCTS ${pages}
    COMMAND "${Python3_EXECUTABLE}" -B "${x86}/translate.py" "${xbe}" "${CMAKE_CURRENT_SOURCE_DIR}/${seed_file}" ${observed_seeds}
        --native "${CMAKE_CURRENT_SOURCE_DIR}/src/xbox/native_services.cpp"
        # Storage dialog result switch, including overwrite of a Studio-edited replay.
        --callback-table 0xa97c0:0xa9800
        --callback-table 0x2d3240:0x2d324c --callback-table 0x2d3250:0x2d335c --callback-table 0x2d3360:0x2d3378
        --callback-table 0x2c0b30:0x2c0b3c
        --callback-table 0xcfd64:0xcfd9c
        --callback-table 0x11e0b0:0x11e0d0
        --callback-table 0x5c638:0x5c70c
        # Scene 3 button animation and menu phase switches in the original update.
        --callback-table 0x72420:0x7243c --callback-table 0x72518:0x72544
        # Scene controller dispatches the event from the selected main-menu mode.
        --callback-table 0x6e2f0:0x6e324
        # Storage menu draw: device kind, phase byte map and the five kind-specific panels.
        --callback-table 0xa41e4:0xa41f8 --callback-table 0xa41f8:0xa420c --callback-table 0xa425c:0xa4270
        # Career camera update indexes its mode byte table at 0x905e4.
        --callback-table 0x905ac:0x905e4
        # Quick Battle's two adjacent switch tables in the selector draw routine.
        --callback-table 0x7be8c:0x7beb0 --callback-table 0x7beb0:0x7bed0
        # Gathering selects grid, mission details or AT/MT drawing through the phase map at 0x97608.
        --callback-table 0x975f4:0x97608
        # Post-finish camera dispatch selects two authored course-node branches at 0x29dde.
        --callback-table 0x2a3b4:0x2a3bc
        # Camera dispatch at 0x174f4/0x175c6 and 0x15760 indexes three pointers per mode.
        # The 44 records end where the ordinary replay mode list starts.
        --callback-table 0x2e3978:0x2e3b88
        # Quick Match draw at 0xea570 maps phases through sixteen bytes to four handlers.
        --callback-table 0xea680:0xea690
        # Network car selector draw uses four mode addresses and a six-way phase table.
        --callback-table 0xae930:0xae958
        --callback-table 0x4ffc0:0x4ffd4
        # Network race settings dispatch six draw phases from 0x59a1f.
        --callback-table 0x59ae4:0x59afc
        # Course 18 installs these interfaces at 0x62304. Its cleanup
        # callback at 0x624d0 runs as the Holiday Drive countdown ends.
        --callback-table 0x2b39d4:0x2b39ec
        # Ordinary post-finish replay director (0x18910) and its camera interface.
        --callback-table 0x29af30:0x29af60
        # Post-race replay draw thunk 0x122960 adjusts this and dispatches to 0x121ee0.
        --callback-table 0x2bba54:0x2bba6c
        # The ordinary post-finish header installs its update and draw interfaces at 0x143d83.
        --callback-table 0x2bc770:0x2bc780
        # Watch fleet parent phase switch and its manufacturer/car child interfaces.
        --callback-table 0x8b804:0x8b834 --callback-table 0x2b41bc:0x2b41dc
        # Official Event map interfaces installed by the career constructor and phase switch at 0x1366dd.
        --callback-table 0x2bc518:0x2bc530 --callback-table 0x1376a4:0x1376fc --callback-table 0x1378fc:0x137910
        # Four sprite modes in the Official race grid draw at 0xb3ed4.
        --callback-table 0xb496c:0xb497c
        # My Garage constructor 0xc5b50 installs three two-slot interfaces, including draw 0xc6250.
        --callback-table 0x2b6c58:0x2b6c70
        # My Garage update dispatches 25 phases through a 16-entry table at 0xc1017.
        --callback-table 0xc2278:0xc22b8 --callback-table 0xc22d4:0xc22f0
        # The corresponding draw at 0xc627c uses a ten-entry phase table.
        --callback-table 0xc6554:0xc657c
        # Original My Garage layout drawer selects one of six sprite record formats.
        --callback-table 0xc094c:0xc0964
        # Career car shop selects states 0..12 at 0x50677, including catalog creation.
        --callback-table 0x50b4c:0x50b80
        # The two shop teardown interfaces installed at 0x50610, used on return to the garage.
        --callback-table 0x2a7000:0x2a7010
        # Car catalog display selects one of seven draw branches at 0x504d5.
        --callback-table 0x505ec:0x50608
        # Manufacturer selector rendering, reached from Time Attack.
        --callback-table 0x86e50:0x86e78
        # Course-selector draw callback dispatches eight phases at 0x81b8d.
        --callback-table 0x82778:0x82798
        # Main course-selection update, including its confirmed selection phase.
        --callback-table 0x81aec:0x81b2c
        # Offline_race_parent_update dispatches its twelve race states here.
        --callback-table 0x126544:0x126574
        # Lamp glare, course sun-flare and car exhaust-effect objects install paired update/draw/teardown interfaces
        # (including 0x2a6b80 -> 0x49ca0 -> 0x42330, previously blocked by .data weak seed 0x42340).
        --callback-table 0x2a6b60:0x2a6b90
        # Race instrument cluster object constructed at 0xb74e9; draw is 0xb4980.
        --callback-table 0x2b5e60:0x2b5e70
        # Course renderer virtual methods; draw modes 3 through 10 switch at 0x2d431.
        --callback-table 0x2a25e8:0x2a2600 --callback-table 0x2d688:0x2d6a8
        # Camera mode selector at 0x15bf3, indexed by the 28 bytes at 0x15d20.
        --callback-table 0x15d08:0x15d20
        # Chronicle preview dispatches both original vehicle draw passes from this interface.
        --callback-table 0x2a2708:0x2a2718
        # Menu destination 6 selects one of sixteen entries at 0xdbff9.
        --callback-table 0xdc26c:0xdc2ac
        --callback-table 0x2b1888:0x2b18a0
        # Six controller remap phases dispatched by the per-port update at 0x100f91.
        --callback-table 0x1013f8:0x101410
        # Options voice-mask setup installs the two 24-slot Xbox voice interfaces
        # through 0x2c7b68 and 0x2c7bf0. Both dispatch on entry to row 12.
        --callback-table 0x2c7b70:0x2c7bd0 --callback-table 0x2c7bf8:0x2c7c58
        # Sofdec installs these seven interfaces from the pointer array at 0x2c6004.
        --callback-table 0x2c6fc4:0x2c6ffc --callback-table 0x2c6f7c:0x2c6fc4
        --callback-table 0x2c6ee0:0x2c6f18 --callback-table 0x2c6ea8:0x2c6ee0
        --callback-table 0x2c6e54:0x2c6e8c --callback-table 0x2c6e1c:0x2c6e54
        --callback-table 0x2c6ca8:0x2c6ce0
        # Opening-movie bit decoder: 9-bit prefixes index bytes at 0x1c7014.
        --callback-table 0x1c6d7c:0x1c7014
        # MovieCtrlSeq virtual methods, including the destructor called on Start.
        --callback-table 0x2b6a18:0x2b6a28
        # Car Information overlay interfaces (installed parts, event eligibility and coordinator, including vtordisp thunk 0x5fe80 -> 0x5f4e0).
        --callback-table 0x2b2708:0x2b2720 --callback-table 0x2b2738:0x2b2768
        # Race pause dialog switch tables in 0x11e9f0 (including Restart Race case 6 at 0x11ec17, previously blocked by .data weak seed 0x11ec40).
        --callback-table 0x11ee00:0x11ee54
        # Other switch jump tables in .text whose case targets collided with bogus 16-byte-aligned .data weak seeds.
        --callback-table 0x9f730:0x9f760 --callback-table 0xd1318:0xd1328
        --callback-table 0xdf840:0xdf854 --callback-table 0xe07f4:0xe0818
        --callback-table 0xe90e4:0xe90fc --callback-table 0xeb8f4:0xeb924
        --callback-table 0xf0830:0xf0844 --callback-table 0xf2d80:0xf2e08
        --callback-table 0xf55bc:0xf55d8 --callback-table 0xf9cdc:0xf9d0c
        --callback-table 0x113fac:0x113ff0 --callback-table 0x125290:0x1252b0
        --callback-table 0x12ba50:0x12ba60 --callback-table 0x16378c:0x1637b0
        --code-sections .text,D3D,D3DX,XGRPH,DSOUND,WMADEC,PSFD00,PSFD_I,PSFD_B,PSFD_P,XONLINE,XNET,XPP --out "${generated}"
    COMMAND "${CMAKE_COMMAND}" -E touch "${generated}/translation.stamp"
    DEPENDS "${xbe}" ${seed_file} src/xbox/native_services.cpp "${CMAKE_CURRENT_LIST_FILE}" "${x86}/translate.py" ${observed_seeds} VERBATIM)
add_custom_target(translate DEPENDS "${generated}/translation.stamp")
if(SGT_CI_TRANSLATION_CACHE)
    include("${CMAKE_CURRENT_LIST_DIR}/ci_translation_cache.cmake")
endif()
if(TARGET translated)
    set(translation_usage INTERFACE)
else()
    set(translation_usage PUBLIC)
    add_library(translated STATIC src/xbox/guest_stops.cpp ${pages} "${x86}/cpu.cpp")
    add_dependencies(translated translate)
    if(SGT_CI_TRANSLATION_CACHE)
        set_target_properties(translated PROPERTIES
            ARCHIVE_OUTPUT_DIRECTORY_RELEASE "${translation_dir}"
            COMPILE_PDB_OUTPUT_DIRECTORY_RELEASE "${translation_dir}"
            COMPILE_PDB_NAME_RELEASE translated)
    endif()
    target_include_directories(translated PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    if(MSVC)
        target_compile_options(translated PRIVATE /MP4 /bigobj /Ob1 /W0)
    else()
        target_compile_options(translated PRIVATE -O2 -fno-strict-aliasing -w)
    endif()
    target_compile_features(translated PRIVATE cxx_std_20)
endif()
target_compile_definitions(translated ${translation_usage} X86_MMIO_PAGE=0xfef00000u)
target_include_directories(translated ${translation_usage} "${x86}")
