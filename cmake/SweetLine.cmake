include(FetchContent)

function(richeditor_add_sweetline)
    set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
    set(SWEETLINE_BUILD_STATIC ON)
    set(SWEETLINE_BUILD_SHARED OFF)
    set(SWEETLINE_BUILD_TESTS OFF)
    set(SWEETLINE_BUILD_ANDROID_JNI OFF)
    set(SWEETLINE_BUILD_APPLE_FRAMEWORK OFF)
    set(SWEETLINE_BUILD_WASM_EMBIND OFF)
    FetchContent_Declare(richeditor_sweetline
            GIT_REPOSITORY https://github.com/FinalScave/SweetLine.git
            GIT_TAG 4cad47c3e17fd8539192c573d9ed84a0165c96b7
            EXCLUDE_FROM_ALL
    )
    FetchContent_MakeAvailable(richeditor_sweetline)

    # Embed the selected profiles so highlighting works without filesystem access at runtime.
    set(profiles "")
    foreach (language IN ITEMS "c|C" "cpp|C++" "csharp|C#" "css|CSS" "go|Go" "html|HTML" "java|Java"
            "javascript|JavaScript" "json|JSON" "kotlin|Kotlin" "python|Python" "rust|Rust" "shell|Shell"
            "sql|SQL" "swift|Swift" "typescript|TypeScript" "yaml|YAML")
        string(REPLACE "|" ";" language "${language}")
        list(GET language 0 id)
        list(GET language 1 label)
        set(profile "${id}")
        if (id STREQUAL "json")
            set(profile json-sweetline)
        endif ()
        set(path "${richeditor_sweetline_SOURCE_DIR}/syntaxes/${profile}.json")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${path}")
        file(READ "${path}" syntax)
        string(APPEND profiles "{{\"${id}\", \"${label}\"}, R\"sl_profile(${syntax})sl_profile\"},\n")
    endforeach ()
    file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/sweetline-include/richeditor_syntax_profiles.inc"
            CONTENT "@profiles@" @ONLY)
endfunction()

richeditor_add_sweetline()
target_include_directories(huxerui_richeditor PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/sweetline-include")
target_link_libraries(huxerui_richeditor PRIVATE SweetLine::sweetline_static)
