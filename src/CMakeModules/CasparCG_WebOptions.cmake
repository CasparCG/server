option(ENABLE_HTML "Enable classic HTML templates" ON)
set(ENABLE_WEB "AUTO" CACHE STRING "Enable the shared CEF renderer (AUTO, ON or OFF)")
set_property(CACHE ENABLE_WEB PROPERTY STRINGS AUTO ON OFF)

# AUTO keeps the legacy ENABLE_HTML switch effective across reconfiguration.
if (ENABLE_WEB STREQUAL "AUTO")
    set(ENABLE_WEB "${ENABLE_HTML}")
endif ()

# Disable the modules for this build without discarding the user's choices.
if (NOT ENABLE_WEB)
    set(ENABLE_HTML OFF)
endif ()
