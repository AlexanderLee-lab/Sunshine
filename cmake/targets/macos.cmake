# macos specific target definitions

add_executable(sunshine-display-mode tools/mac-remote-display/session-mode.m)
target_compile_options(sunshine-display-mode PRIVATE -fobjc-arc)
target_link_libraries(sunshine-display-mode PRIVATE "-framework Foundation" "-framework CoreGraphics")
add_dependencies(sunshine sunshine-display-mode)

add_executable(sunshine-status tools/mac-remote-display/status.m)
target_compile_options(sunshine-status PRIVATE -fobjc-arc)
target_link_libraries(sunshine-status PRIVATE "-framework AVFoundation" "-framework Cocoa" "-framework CoreGraphics" "-framework VideoToolbox")
add_dependencies(sunshine sunshine-status)

if (SUNSHINE_BUILD_HOMEBREW)
    target_link_options(sunshine PRIVATE LINKER:-sectcreate,__TEXT,__info_plist,${APPLE_PLIST_FILE})
else()
    set_target_properties(sunshine-display-mode PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/${CMAKE_PROJECT_NAME}.app/Contents/MacOS")
    set_target_properties(sunshine-status PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/${CMAKE_PROJECT_NAME}.app/Contents/MacOS")

    # .app build
    # Qt plugins retain @rpath dependencies after deployment into the bundle.
    set_target_properties(sunshine PROPERTIES
            INSTALL_RPATH "@executable_path/../Frameworks"
            OUTPUT_NAME "${CMAKE_PROJECT_NAME}"
            MACOSX_BUNDLE_BUNDLE_NAME "${CMAKE_PROJECT_NAME}"
            MACOSX_BUNDLE_GUI_IDENTIFIER "${PROJECT_FQDN}"
            MACOSX_BUNDLE_INFO_PLIST "${APPLE_PLIST_FILE}"
            MACOSX_BUNDLE_ICON_FILE "sunshine.icns"
            MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
            MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}")

    # Stage resources after Vite finishes, including on builds that do not relink Sunshine.
    set(_bundle_resources_dir "$<TARGET_BUNDLE_CONTENT_DIR:sunshine>/Resources")
    add_custom_target(sunshine_bundle_resources
            COMMENT "Copying bundle resources to build tree"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${_bundle_resources_dir}"
            COMMAND "${CMAKE_COMMAND}" -E copy_directory "${CMAKE_BINARY_DIR}/assets" "${_bundle_resources_dir}/assets"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    "${PROJECT_SOURCE_DIR}/src_assets/macos/build/sunshine.icns"
                    "${_bundle_resources_dir}/sunshine.icns"
            VERBATIM)
    add_dependencies(sunshine_bundle_resources web-ui)
    add_dependencies(sunshine sunshine_bundle_resources)
endif()

# Tell linker to dynamically load these symbols at runtime, in case they're unavailable:
target_link_options(sunshine PRIVATE -Wl,-U,_CGPreflightScreenCaptureAccess -Wl,-U,_CGRequestScreenCaptureAccess)
