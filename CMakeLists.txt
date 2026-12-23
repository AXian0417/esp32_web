if("${CONFIG_WEB_PASSWORD}" STREQUAL "" AND NOT CMAKE_BUILD_EARLY_EXPANSION)
    message(WARNING "esp32_web: CONFIG_WEB_PASSWORD is empty, nobody can log in to WEB_AUTH routes")
endif()

set(srcs "src/core.c" "src/auth.c")
if(CONFIG_WEB_SHELL)
    list(APPEND srcs "src/shell.c" "src/modules.c" "src/password.c")    # espressif/cjson comes from idf_component.yml
endif()

# With the shell the login page is generated with the skin's colours (below).
set(embed "")
if(NOT CONFIG_WEB_SHELL)
    set(embed "web/login.html")
endif()

idf_component_register(SRCS ${srcs}
                       INCLUDE_DIRS "include"
                       PRIV_INCLUDE_DIRS "src"
                       REQUIRES esp_http_server
                       PRIV_REQUIRES nvs_flash mbedtls esp_timer lwip
                       EMBED_TXTFILES ${embed})

# idf_component.yml evaluates $CONFIG{WEB_SHELL} against the config of the previous configure run, so
# after sdkconfig is edited by hand this run misses espressif/cjson. Failing at configure time (not at
# compile time) makes the next build configure again, now with the new config. cjson must be among this
# component's own managed requirements: another component pulling it into the build is not enough.
if(CONFIG_WEB_SHELL AND NOT CMAKE_BUILD_EARLY_EXPANSION)
    idf_component_get_property(managed ${COMPONENT_NAME} MANAGED_REQUIRES)
    idf_component_get_property(managed_priv ${COMPONENT_NAME} MANAGED_PRIV_REQUIRES)
    if(NOT "espressif__cjson" IN_LIST managed AND NOT "espressif__cjson" IN_LIST managed_priv)
        message(FATAL_ERROR "esp32_web: CONFIG_WEB_SHELL needs espressif/cjson, which this configure run "
                            "did not add (sdkconfig edited by hand): build again")
    endif()
endif()

# tools/pack_shell.py checks the shell for colour literals and its size, joins the colour and style
# halves of the skin into theme.css, gzips the shell into the build directory (embedded as
# shell_<name>.gz) and writes the skinned login page.
if(CONFIG_WEB_SHELL AND NOT CMAKE_BUILD_EARLY_EXPANSION)
    idf_build_get_property(project_dir PROJECT_DIR)
    # One half of the skin: the built-in file, or for <option>_CUSTOM the path relative to the project.
    function(skin_part var option builtin)
        if(CONFIG_${option}_CUSTOM)
            set(path "${CONFIG_${option}_PATH}")
            get_filename_component(file "${path}" ABSOLUTE BASE_DIR "${project_dir}")
            if("${path}" STREQUAL "" OR NOT EXISTS "${file}" OR IS_DIRECTORY "${file}")
                message(FATAL_ERROR "esp32_web: CONFIG_${option}_PATH \"${path}\": no such file (relative paths start at ${project_dir})")
            endif()
            set(${var} "${file}" PARENT_SCOPE)
        else()
            set(${var} "${builtin}" PARENT_SCOPE)
        endif()
    endfunction()
    # Built-in halves: web/skins/<dir>/<name>.css, selected by CONFIG_<option>_<NAME>.
    function(builtin var option dir)
        foreach(name ${ARGN})
            string(TOUPPER "${name}" upper)
            if(CONFIG_${option}_${upper})
                set(${var} "${CMAKE_CURRENT_LIST_DIR}/web/skins/${dir}/${name}.css" PARENT_SCOPE)
            endif()
        endforeach()
    endfunction()
    builtin(colors_file WEB_COLORS colors sky emerald)
    builtin(style_file WEB_STYLE styles terminal soft brutal editorial pill)
    skin_part(colors WEB_COLORS "${colors_file}")
    skin_part(style WEB_STYLE "${style_file}")
    idf_build_get_property(python PYTHON)
    set(web "${CMAKE_CURRENT_LIST_DIR}/web")
    set(script "${CMAKE_CURRENT_LIST_DIR}/tools/pack_shell.py")
    set(gz "")
    foreach(name index.html app.js base.css theme.css)
        list(APPEND gz "${CMAKE_CURRENT_BINARY_DIR}/shell_${name}.gz")
    endforeach()
    set(login "${CMAKE_CURRENT_BINARY_DIR}/login.html")
    add_custom_command(OUTPUT ${gz} "${login}"
                       COMMAND "${python}" "${script}" "${web}" "${colors}" "${style}" "${CMAKE_CURRENT_BINARY_DIR}"
                       DEPENDS "${script}" "${web}/index.html" "${web}/app.js" "${web}/base.css"
                               "${web}/login.html" "${colors}" "${style}"
                       VERBATIM)
    foreach(out ${gz})
        target_add_binary_data(${COMPONENT_LIB} "${out}" BINARY)
    endforeach()
    target_add_binary_data(${COMPONENT_LIB} "${login}" TEXT)
endif()
