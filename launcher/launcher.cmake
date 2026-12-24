# ProjectVestroia.exe. Kept apart from CMakeLists.txt so that changes here never count as a change of the game
# (launcher/rebuild.cpp: everything in launcher/ is ignored when deciding whether Bakugan.exe must be rebuilt).

# Google login (docs/GOOGLE_DRIVE.md): ID and key of the project, from the environment (GitHub Actions secrets) or
# from config/google_client.ini (not in git). Without them the launcher builds without the cloud saves.
set(GOOGLE_ID "$ENV{GOOGLE_CLIENT_ID}")
set(GOOGLE_SECRET "$ENV{GOOGLE_CLIENT_SECRET}")
set(GOOGLE_INI ${CMAKE_CURRENT_SOURCE_DIR}/config/google_client.ini)
file(GLOB GOOGLE_INI_FOUND CONFIGURE_DEPENDS ${GOOGLE_INI}) # noticed when it appears after the first configure
if(NOT GOOGLE_ID AND GOOGLE_INI_FOUND)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${GOOGLE_INI})
    file(STRINGS ${GOOGLE_INI} GOOGLE_LINES)
    foreach(line IN LISTS GOOGLE_LINES)
        if(line MATCHES "^ *client_id *= *([^ ]+) *$")
            set(GOOGLE_ID "${CMAKE_MATCH_1}")
        elseif(line MATCHES "^ *client_secret *= *([^ ]+) *$")
            set(GOOGLE_SECRET "${CMAKE_MATCH_1}")
        endif()
    endforeach()
endif()
string(STRIP "${GOOGLE_ID}" GOOGLE_ID)
string(STRIP "${GOOGLE_SECRET}" GOOGLE_SECRET)
if((GOOGLE_ID AND NOT GOOGLE_ID MATCHES "^[A-Za-z0-9._-]+$") OR (GOOGLE_SECRET AND NOT GOOGLE_SECRET MATCHES "^[A-Za-z0-9._-]+$"))
    message(FATAL_ERROR "GOOGLE_CLIENT_ID / GOOGLE_CLIENT_SECRET: unexpected characters (see docs/GOOGLE_DRIVE.md)")
endif()
if(GOOGLE_ID)
    message(STATUS "Launcher: Google login enabled")
else()
    message(STATUS "Launcher: no Google client ID, cloud saves disabled (docs/GOOGLE_DRIVE.md)")
endif()
file(CONFIGURE OUTPUT ${CMAKE_BINARY_DIR}/generated/google_client.h CONTENT
    "#define VESTROIA_GOOGLE_ID \"${GOOGLE_ID}\"\n#define VESTROIA_GOOGLE_SECRET \"${GOOGLE_SECRET}\"\n")

set(LAUNCHER_DIR ${CMAKE_CURRENT_SOURCE_DIR}/launcher)
add_executable(ProjectVestroia WIN32
    ${LAUNCHER_DIR}/main.cpp ${LAUNCHER_DIR}/update.cpp ${LAUNCHER_DIR}/rebuild.cpp ${LAUNCHER_DIR}/relocate.cpp
    ${LAUNCHER_DIR}/http.cpp ${LAUNCHER_DIR}/google_auth.cpp ${LAUNCHER_DIR}/cloud.cpp ${LAUNCHER_DIR}/recomp.cpp
    ${LAUNCHER_DIR}/launcher.rc)
target_include_directories(ProjectVestroia PRIVATE ${CMAKE_BINARY_DIR}/generated)
target_link_libraries(ProjectVestroia PRIVATE VestroiaCommon ImGui miniz d3d11 dxgi d3dcompiler comdlg32 shell32 ole32 winhttp dwmapi
    crypt32 bcrypt ws2_32)
target_compile_definitions(ProjectVestroia PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS)
target_compile_options(ProjectVestroia PRIVATE /EHsc /Z7)
target_link_options(ProjectVestroia PRIVATE /DEBUG)
