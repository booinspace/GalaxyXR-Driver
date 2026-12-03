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

    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(GXR_CAIRO QUIET IMPORTED_TARGET cairo)
    endif()
    if(GXR_CAIRO_FOUND)
        set(gxr_openvr_library "${GXR_SOURCE_ROOT}/ThirdParty/openvr/lib/linux64/libopenvr_api.so")
        add_executable(galaxyxr-dashboard linux/Dashboard.cpp)
        target_compile_features(galaxyxr-dashboard PRIVATE cxx_std_17)
        target_include_directories(galaxyxr-dashboard SYSTEM PRIVATE
            ../ThirdParty/json/include ../ThirdParty/openvr/headers)
        target_link_libraries(galaxyxr-dashboard PRIVATE "${gxr_openvr_library}" PkgConfig::GXR_CAIRO)
        set_target_properties(galaxyxr-dashboard PROPERTIES INSTALL_RPATH "$ORIGIN")
        install(TARGETS galaxyxr-dashboard RUNTIME DESTINATION "${gxr_binary_dir}")
        install(FILES "${gxr_openvr_library}" DESTINATION "${gxr_binary_dir}")
        install(FILES linux/galaxyxr-dashboard.vrmanifest DESTINATION "${gxr_package_dir}")
        install(FILES ../GalaxyXRDriverGUI/src-tauri/icons/icon.png
            DESTINATION "${gxr_package_dir}" RENAME galaxyxr-dashboard.png)
    endif()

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

    find_package(Vulkan QUIET)
    if(Vulkan_FOUND)
        include(CheckCXXSourceCompiles)
        include(CMakePushCheckState)
        cmake_push_check_state(RESET)
        set(CMAKE_REQUIRED_INCLUDES ${Vulkan_INCLUDE_DIRS})
        check_cxx_source_compiles("
            #include <vulkan/vulkan.h>
            int main() { return sizeof(VkVideoEncodeH265RateControlLayerInfoKHR) == 0; }
        " GXR_VULKAN_VIDEO_HEADERS)
        cmake_pop_check_state()
    endif()
    if(Vulkan_FOUND AND GXR_VULKAN_VIDEO_HEADERS)
        add_library(galaxyxr_vulkan_trace SHARED linux/VulkanImageTrace.cpp)
        target_compile_features(galaxyxr_vulkan_trace PRIVATE cxx_std_17)
        target_include_directories(galaxyxr_vulkan_trace SYSTEM PRIVATE
            ${Vulkan_INCLUDE_DIRS} ../ThirdParty/json/include)
        set_target_properties(galaxyxr_vulkan_trace PROPERTIES CXX_VISIBILITY_PRESET hidden)
        install(TARGETS galaxyxr_vulkan_trace LIBRARY DESTINATION "${gxr_binary_dir}")
        find_program(GXR_GLSLC glslc)
        if(GXR_GLSLC)
            set(live_color_spirv "${CMAKE_CURRENT_BINARY_DIR}/galaxyxr-vrlink-color.spv")
            set(live_color_source "${CMAKE_CURRENT_SOURCE_DIR}/DriverFiles/resources/shaders/vulkan/color_pass.comp")
            add_custom_command(OUTPUT "${live_color_spirv}"
                COMMAND "${GXR_GLSLC}" --target-env=vulkan1.0 -DGXR_IMAGE_FORMAT=rgba16f -DGXR_STATIC_COLOR_PASS
                    "${live_color_source}" -o "${live_color_spirv}"
                DEPENDS "${live_color_source}" VERBATIM)
            add_custom_target(galaxyxr_vrlink_color_shader DEPENDS "${live_color_spirv}")
            add_dependencies(galaxyxr_vulkan_trace galaxyxr_vrlink_color_shader)
            install(FILES "${live_color_spirv}" DESTINATION "${gxr_binary_dir}")
        endif()
        file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/trace/VkLayer_GalaxyXR_image_trace.json" CONTENT
            "{\n  \"file_format_version\": \"1.2.0\",\n  \"layer\": {\n    \"name\": \"VK_LAYER_GALAXYXR_image_trace\",\n    \"type\": \"GLOBAL\",\n    \"library_path\": \"$<TARGET_FILE:galaxyxr_vulkan_trace>\",\n    \"api_version\": \"1.3.0\",\n    \"implementation_version\": \"1\",\n    \"description\": \"Galaxy XR read-only Vulkan image metadata trace\"\n  }\n}\n")
    endif()

    include(CTest)
    if(BUILD_TESTING)
        if(Vulkan_FOUND AND GXR_VULKAN_VIDEO_HEADERS)
            add_executable(galaxyxr_encoder_status_test tests/LinuxVulkanEncoderStatusTest.cpp)
            target_compile_features(galaxyxr_encoder_status_test PRIVATE cxx_std_17)
            target_include_directories(galaxyxr_encoder_status_test SYSTEM PRIVATE
                ${Vulkan_INCLUDE_DIRS} ../ThirdParty/json/include)
            add_test(NAME galaxyxr_linux_encoder_status COMMAND galaxyxr_encoder_status_test
                "${CMAKE_CURRENT_BINARY_DIR}/test-encoder-status.json")
        endif()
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
        find_program(GXR_GLSLC glslc)
        if(Vulkan_FOUND AND GXR_VULKAN_VIDEO_HEADERS AND GXR_GLSLC)
            set(color_source "${CMAKE_CURRENT_SOURCE_DIR}/DriverFiles/resources/shaders/vulkan/color_pass.comp")
            set(color_spirv "${CMAKE_CURRENT_BINARY_DIR}/galaxyxr-color-pass.spv")
            add_custom_command(OUTPUT "${color_spirv}"
                COMMAND "${GXR_GLSLC}" --target-env=vulkan1.0 "${color_source}" -o "${color_spirv}"
                DEPENDS "${color_source}" VERBATIM)
            set(color_half_spirv "${CMAKE_CURRENT_BINARY_DIR}/galaxyxr-color-pass-rgba16f.spv")
            add_custom_command(OUTPUT "${color_half_spirv}"
                COMMAND "${GXR_GLSLC}" --target-env=vulkan1.0 -DGXR_IMAGE_FORMAT=rgba16f
                    "${color_source}" -o "${color_half_spirv}"
                DEPENDS "${color_source}" VERBATIM)
            add_custom_target(galaxyxr_color_shader DEPENDS "${color_spirv}" "${color_half_spirv}")
            set(distortion_spirv "${CMAKE_CURRENT_BINARY_DIR}/galaxyxr-distort-eye.spv")
            set(distortion_source "${CMAKE_CURRENT_SOURCE_DIR}/DriverFiles/resources/shaders/vulkan/distort_eye.comp")
            add_custom_command(OUTPUT "${distortion_spirv}"
                COMMAND "${GXR_GLSLC}" --target-env=vulkan1.0 "${distortion_source}" -o "${distortion_spirv}"
                DEPENDS "${distortion_source}" VERBATIM)
            add_custom_target(galaxyxr_distortion_shader DEPENDS "${distortion_spirv}")
            add_executable(galaxyxr_vulkan_color_test tests/LinuxVulkanColorTest.cpp)
            target_compile_features(galaxyxr_vulkan_color_test PRIVATE cxx_std_17)
            target_link_libraries(galaxyxr_vulkan_color_test PRIVATE Vulkan::Vulkan)
            target_include_directories(galaxyxr_vulkan_color_test SYSTEM PRIVATE ../ThirdParty/json/include)
            add_dependencies(galaxyxr_vulkan_color_test galaxyxr_color_shader)
            add_dependencies(galaxyxr_vulkan_color_test galaxyxr_distortion_shader)
            add_test(NAME galaxyxr_vulkan_color COMMAND galaxyxr_vulkan_color_test "${color_spirv}")
            add_test(NAME galaxyxr_vulkan_color_vrlink_format
                COMMAND galaxyxr_vulkan_color_test "${color_half_spirv}" rgba16f-in-place)
            add_dependencies(galaxyxr_vulkan_color_test galaxyxr_vrlink_color_shader)
            file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/color-fixture.json"
                "{\"linuxImageProcessing\": {\"enabled\": true}, \"streamFrame\": {\"brightness\": 0.5, \"saturation\": 0, \"contrast\": 25, \"contrastMidpoint\": 20, \"contrastLinear\": true}}")
            add_test(NAME galaxyxr_vulkan_color_vrlink_insert
                COMMAND galaxyxr_vulkan_color_test "${color_half_spirv}" rgba16f-in-place
                    "${live_color_spirv}" "${CMAKE_CURRENT_BINARY_DIR}/color-fixture.json")
            add_test(NAME galaxyxr_vulkan_distortion
                COMMAND galaxyxr_vulkan_color_test "${distortion_spirv}" distortion
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/stream-frame-distortion.json")
            set_tests_properties(galaxyxr_vulkan_color galaxyxr_vulkan_color_vrlink_format
                galaxyxr_vulkan_color_vrlink_insert galaxyxr_vulkan_distortion PROPERTIES SKIP_RETURN_CODE 77)
        endif()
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
