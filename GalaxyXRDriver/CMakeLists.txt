cmake_minimum_required(VERSION 3.12) # Specify a modern CMake version

# External artifacts (2026-10-08): compiler state must stay outside source.
get_filename_component(GXR_SOURCE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." REALPATH)
get_filename_component(GXR_BINARY_ROOT "${CMAKE_BINARY_DIR}" REALPATH)
string(FIND "${GXR_BINARY_ROOT}/" "${GXR_SOURCE_ROOT}/" GXR_IN_SOURCE)
if(GXR_IN_SOURCE EQUAL 0)
    message(FATAL_ERROR "Use an external build directory: cmake -S GalaxyXRDriver -B ../builds/GalaxyXR-Driver/build/cmake")
endif()
project(MyProject LANGUAGES CXX)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    if(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
        message(FATAL_ERROR "The desktop SteamVR driver requires a Linux x86-64 target")
    endif()

    option(GXR_INSTALL_DESKTOP "Install Galaxy XR Companion into the desktop app menu" OFF)
    set(gxr_package_dir ".")
    set(gxr_binary_dir "bin/linux64")
    if(GXR_INSTALL_DESKTOP)
        set(gxr_package_dir "share/galaxyxr-companion")
        set(gxr_binary_dir "${gxr_package_dir}/bin/linux64")
        configure_file(linux/InstallDesktopEntry.cmake.in InstallDesktopEntry.cmake @ONLY)
        install(FILES ../GalaxyXRDriverGUI/src-tauri/icons/icon.png
            DESTINATION share/icons/hicolor/512x512/apps RENAME com.sboys3.GalaxyXRCompanionLinux.png)
        install(SCRIPT "${CMAKE_CURRENT_BINARY_DIR}/InstallDesktopEntry.cmake")
    endif()

    add_library(driver_GalaxyXRNative SHARED linux/Driver.cpp)
    target_compile_features(driver_GalaxyXRNative PRIVATE cxx_std_17)
    target_compile_definitions(driver_GalaxyXRNative PRIVATE VENDOR_GALAXYXR)
    target_include_directories(driver_GalaxyXRNative SYSTEM PRIVATE
        ../ThirdParty/json/include ../ThirdParty/openvr/headers)
    set_target_properties(driver_GalaxyXRNative PROPERTIES
        PREFIX "" CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN YES)
    set_property(TARGET driver_GalaxyXRNative APPEND_STRING PROPERTY LINK_FLAGS " -Wl,--no-undefined")

    add_executable(galaxyxr-stream-settings linux/StreamSettings.cpp)
    target_compile_features(galaxyxr-stream-settings PRIVATE cxx_std_17)
    target_include_directories(galaxyxr-stream-settings SYSTEM PRIVATE
        ../ThirdParty/json/include ../ThirdParty/openvr/headers)
    install(TARGETS galaxyxr-stream-settings RUNTIME DESTINATION "${gxr_binary_dir}")

    # Keep the canonical version and resource tree shared with the Windows vendor build.
    set(manifest "${CMAKE_CURRENT_SOURCE_DIR}/DriverFiles/driver.vrdrivermanifest")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${manifest}")
    file(READ "${manifest}" manifest_text)
    string(REPLACE "\"CustomHeadsetOpenVR\"" "\"GalaxyXRNative\"" manifest_text "${manifest_text}")
    string(REPLACE "\"redirectsDisplay\": true" "\"redirectsDisplay\": false" manifest_text "${manifest_text}")
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/driver.vrdrivermanifest" "${manifest_text}")
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/driver.vrdrivermanifest" linux/README.md ../LICENSE
        DESTINATION "${gxr_package_dir}")
    install(PROGRAMS linux/companion.py DESTINATION "${gxr_package_dir}" RENAME galaxyxr-companion)
    install(DIRECTORY DriverFiles/resources DESTINATION "${gxr_package_dir}")
    install(TARGETS driver_GalaxyXRNative LIBRARY DESTINATION "${gxr_binary_dir}")

    include(CTest)
    if(BUILD_TESTING)
        add_executable(galaxyxr_linux_driver_test tests/LinuxDriverTest.cpp)
        target_compile_features(galaxyxr_linux_driver_test PRIVATE cxx_std_17)
        target_include_directories(galaxyxr_linux_driver_test SYSTEM PRIVATE ../ThirdParty/openvr/headers)
        target_link_libraries(galaxyxr_linux_driver_test PRIVATE ${CMAKE_DL_LIBS})
        add_dependencies(galaxyxr_linux_driver_test driver_GalaxyXRNative)
        add_test(NAME galaxyxr_linux_driver COMMAND galaxyxr_linux_driver_test
            "$<TARGET_FILE:driver_GalaxyXRNative>" "${CMAKE_CURRENT_BINARY_DIR}/test-config")
        # Keep the portable pose and color policies building on Linux before
        # wiring them into the platform-specific pose and image paths.
        foreach(policy_test ControllerPoseEpochTest ControllerPoseDispatchTest
                            ControllerMasterPolicyTest SdrColorPolicyTest)
            add_executable(${policy_test} tests/${policy_test}.cpp)
            target_compile_features(${policy_test} PRIVATE cxx_std_17)
            target_compile_definitions(${policy_test} PRIVATE VENDOR_GALAXYXR)
            target_include_directories(${policy_test} SYSTEM PRIVATE ../ThirdParty/openvr/headers)
            add_test(NAME ${policy_test} COMMAND ${policy_test})
        endforeach()
        find_package(Python3 QUIET COMPONENTS Interpreter)
        if(Python3_Interpreter_FOUND)
            add_test(NAME galaxyxr_linux_companion COMMAND ${CMAKE_COMMAND} -E env
                "GXR_STREAM_SETTINGS_TEST=$<TARGET_FILE:galaxyxr-stream-settings>" "${Python3_EXECUTABLE}" -B
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/LinuxCompanionTest.py")
        endif()
    endif()
    return()
endif()

# Find all .cpp files in the src directory and store them in a variable
file(GLOB_RECURSE SOURCE_FILES "src/*.cpp")

# Add a library target using all the found source files
ADD_LIBRARY(driver_GalaxyXRDriver SHARED ${SOURCE_FILES} ../ThirdParty/easywsclient/easywsclient.cpp)

target_include_directories(driver_GalaxyXRDriver PUBLIC ../ThirdParty/json/include)
target_include_directories(driver_GalaxyXRDriver PUBLIC ../ThirdParty/openvr/headers)

set_target_properties(driver_GalaxyXRDriver PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)

add_custom_command(TARGET driver_GalaxyXRDriver POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E rm -rf GalaxyXRDriver
    COMMAND ${CMAKE_COMMAND} -E make_directory GalaxyXRDriver/bin/linux64
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_CURRENT_SOURCE_DIR}/DriverFiles GalaxyXRDriver
    COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:driver_GalaxyXRDriver> GalaxyXRDriver/bin/linux64/driver_CustomHeadsetOpenVR.so
)

# cmake -S GalaxyXRDriver -B ../builds/GalaxyXR-Driver/build/cmake
# cmake --build ../builds/GalaxyXR-Driver/build/cmake --parallel
