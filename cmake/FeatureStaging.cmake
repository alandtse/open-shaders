# Shared definition of the Alpha/Beta release-stage rule. Included by the build
# (CMakeLists.txt, feeding FEATURE_ALPHA_NAMES/FEATURE_BETA_NAMES) and by the
# standalone emitter (cmake/emit-default-disabled-features.cmake) so there is
# ONE implementation; the CI guard then verifies the Python cache builder
# (tools/build-shader-cache.py's default_disabled_features(), via
# tools/feature_version_audit.py's line-anchored match) against this same logic.

# Sets ${out_var} to the lowercase, stripped lines of a feature .ini's [Info]
# sections. Reads one physical line at a time because brackets in comments and
# values affect CMake list splitting.
function(feature_ini_info content out_var)
    string(ASCII 239 187 191 _bom)
    string(REGEX REPLACE "^${_bom}" "" _text "${content}\n")
    set(_info "")
    set(_in_info FALSE)
    while(NOT _text STREQUAL "")
        string(FIND "${_text}" "\n" _line_end)
        string(SUBSTRING "${_text}" 0 ${_line_end} _line)
        math(EXPR _next_line "${_line_end} + 1")
        string(SUBSTRING "${_text}" ${_next_line} -1 _text)
        string(STRIP "${_line}" _line)
        string(TOLOWER "${_line}" _line)
        if(_line MATCHES "^\\[([^]]+)\\]")
            if(CMAKE_MATCH_1 STREQUAL "info")
                set(_in_info TRUE)
            else()
                set(_in_info FALSE)
            endif()
        elseif(_in_info)
            string(APPEND _info "${_line}\n")
        endif()
    endwhile()
    set(${out_var} "${_info}" PARENT_SCOPE)
endfunction()

# Sets ${out_alpha_var}/${out_beta_var} to TRUE/FALSE from feature_ini_info()
# text. Alpha takes precedence when both are set; absent or non-truthy means
# Release. Anchored to a line start ((^|[\r\n]); CMake regex has no multiline
# mode) so a settings key ending in "alpha"/"beta" (e.g. WaterAlpha = 1) is not
# mistaken for a stage flag. Keep the regex in sync with
# tools/feature_version_audit.py's line-anchored match.
function(feature_ini_stage content out_alpha_var out_beta_var)
    set(_alpha "")
    set(_beta "")
    # NOTE: guard on the match-result variable, not CMAKE_MATCH_2 directly --
    # CMAKE_MATCH_2 retains its prior value from an unrelated regex when this
    # REGEX MATCH misses.
    string(
        REGEX MATCH "(^|[\r\n])[ \t]*[Aa]lpha[ \t]*=[ \t]*([A-Za-z0-9]+)"
        _alpha_match
        "${content}"
    )
    if(_alpha_match)
        string(TOLOWER "${CMAKE_MATCH_2}" _alpha)
    endif()
    string(
        REGEX MATCH "(^|[\r\n])[ \t]*[Bb]eta[ \t]*=[ \t]*([A-Za-z0-9]+)"
        _beta_match
        "${content}"
    )
    if(_beta_match)
        string(TOLOWER "${CMAKE_MATCH_2}" _beta)
    endif()
    if(_alpha MATCHES "^(true|1|yes|on)$")
        set(${out_alpha_var} TRUE PARENT_SCOPE)
    else()
        set(${out_alpha_var} FALSE PARENT_SCOPE)
    endif()
    if(
        NOT _alpha MATCHES "^(true|1|yes|on)$"
        AND _beta MATCHES "^(true|1|yes|on)$"
    )
        set(${out_beta_var} TRUE PARENT_SCOPE)
    else()
        set(${out_beta_var} FALSE PARENT_SCOPE)
    endif()
endfunction()

function(feature_ini_default_disabled content is_alpha is_beta out_var)
    string(TOLOWER "${content}" _content)
    if(
        _content
            MATCHES
            "(^|[\r\n])[ \t]*enableatboot[ \t]*=[ \t]*(false|0|no|off)([ \t\r\n;#]|$)"
    )
        set(${out_var} TRUE PARENT_SCOPE)
    elseif(
        (is_alpha OR is_beta)
        AND NOT _content
            MATCHES
            "(^|[\r\n])[ \t]*enableatboot[ \t]*=[ \t]*(true|1|yes|on)([ \t\r\n;#]|$)"
    )
        set(${out_var} TRUE PARENT_SCOPE)
    else()
        set(${out_var} FALSE PARENT_SCOPE)
    endif()
endfunction()
