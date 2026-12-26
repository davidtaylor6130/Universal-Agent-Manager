# One normalised build feature list. Native targets, the runner, tests and the Vite bundle
# all read these 0/1 values, so -DUAM_ENABLE_SSH=0, OFF or FALSE mean the same everywhere.
option(UAM_ENABLE_COMPUTER_USE "Include UAM computer use and platform input/capture support." ON)
option(UAM_ENABLE_SSH "Include SSH remote execution and bundled helpers." ON)
option(UAM_ENABLE_MOBILE_COMPANION "Include the mobile companion server and frontend." ON)
option(UAM_ENABLE_RUNTIME_GEMINI_CLI "Enable Gemini CLI runtime backend." ON)
option(UAM_ENABLE_RUNTIME_CODEX_CLI "Enable Codex CLI runtime backend." ON)
option(UAM_ENABLE_RUNTIME_CLAUDE_CLI "Enable Claude Code CLI runtime backend." ON)
option(UAM_ENABLE_RUNTIME_OPENCODE_CLI "Enable OpenCode CLI runtime backend." ON)
option(UAM_ENABLE_RUNTIME_COPILOT_CLI "Enable GitHub Copilot CLI runtime backend." ON)
option(UAM_ENABLE_RUNTIME_ANTIGRAVITY_CLI "Enable Antigravity CLI terminal runtime backend." ON)

# <frontend name>=<CMake option>; providers stay in canonical order (first enabled is the default).
set(UAM_BUILD_FEATURES
  COMPUTER_USE=UAM_ENABLE_COMPUTER_USE
  SSH=UAM_ENABLE_SSH
  MOBILE_COMPANION=UAM_ENABLE_MOBILE_COMPANION
  GEMINI=UAM_ENABLE_RUNTIME_GEMINI_CLI
  CODEX=UAM_ENABLE_RUNTIME_CODEX_CLI
  CLAUDE=UAM_ENABLE_RUNTIME_CLAUDE_CLI
  OPENCODE=UAM_ENABLE_RUNTIME_OPENCODE_CLI
  COPILOT=UAM_ENABLE_RUNTIME_COPILOT_CLI
  ANTIGRAVITY=UAM_ENABLE_RUNTIME_ANTIGRAVITY_CLI
)

set(UAM_FEATURE_DEFINITIONS)
set(UAM_PROVIDER_DEFINITIONS)
set(UAM_UI_FEATURE_ENV)
set(UAM_ENABLED_PROVIDER_COUNT 0)
foreach(_uam_feature IN LISTS UAM_BUILD_FEATURES)
  string(REPLACE "=" ";" _uam_feature "${_uam_feature}")
  list(GET _uam_feature 0 _uam_feature_name)
  list(GET _uam_feature 1 _uam_feature_option)
  if(${_uam_feature_option})
    set(_uam_feature_value 1)
  else()
    set(_uam_feature_value 0)
  endif()
  set(UAM_FEATURE_${_uam_feature_name} ${_uam_feature_value})
  list(APPEND UAM_UI_FEATURE_ENV "UAM_FEATURE_${_uam_feature_name}=${_uam_feature_value}")
  if(_uam_feature_option MATCHES "^UAM_ENABLE_RUNTIME_")
    list(APPEND UAM_PROVIDER_DEFINITIONS "${_uam_feature_option}=${_uam_feature_value}")
    math(EXPR UAM_ENABLED_PROVIDER_COUNT "${UAM_ENABLED_PROVIDER_COUNT} + ${_uam_feature_value}")
  else()
    list(APPEND UAM_FEATURE_DEFINITIONS "${_uam_feature_option}=${_uam_feature_value}")
  endif()
endforeach()

# A restricted build excludes at least one provider or feature.
set(UAM_RESTRICTED_BUILD OFF)
foreach(_uam_feature_value IN LISTS UAM_FEATURE_DEFINITIONS UAM_PROVIDER_DEFINITIONS)
  if(_uam_feature_value MATCHES "=0$")
    set(UAM_RESTRICTED_BUILD ON)
  endif()
endforeach()

# Opt-in, best-effort generic ACP agent (#523). It is off by default, so leaving it off does not make a build
# restricted and it never counts as the one provider a build must include. Targets that do not receive this
# definition compile it as off (see build_features.h).
option(UAM_ENABLE_RUNTIME_CUSTOM_ACP "Enable the best-effort Custom ACP agent provider." OFF)
if(UAM_ENABLE_RUNTIME_CUSTOM_ACP)
  set(UAM_FEATURE_CUSTOM_ACP 1)
else()
  set(UAM_FEATURE_CUSTOM_ACP 0)
endif()
list(APPEND UAM_PROVIDER_DEFINITIONS "UAM_ENABLE_RUNTIME_CUSTOM_ACP=${UAM_FEATURE_CUSTOM_ACP}")
list(APPEND UAM_UI_FEATURE_ENV "UAM_FEATURE_CUSTOM_ACP=${UAM_FEATURE_CUSTOM_ACP}")

# Opt-in signed webhook triggers for automation schedules (#518). Off by default, so leaving it off does not make a
# build restricted. They are served by the phone access listener, so they need UAM_ENABLE_MOBILE_COMPANION.
option(UAM_ENABLE_WEBHOOKS "Enable signed webhook triggers for automation schedules (needs UAM_ENABLE_MOBILE_COMPANION)." OFF)
if(UAM_ENABLE_WEBHOOKS AND NOT UAM_ENABLE_MOBILE_COMPANION)
  message(FATAL_ERROR "UAM_ENABLE_WEBHOOKS requires UAM_ENABLE_MOBILE_COMPANION=ON.")
endif()
if(UAM_ENABLE_WEBHOOKS)
  set(UAM_FEATURE_WEBHOOKS 1)
else()
  set(UAM_FEATURE_WEBHOOKS 0)
endif()
list(APPEND UAM_FEATURE_DEFINITIONS "UAM_ENABLE_WEBHOOKS=${UAM_FEATURE_WEBHOOKS}")
list(APPEND UAM_UI_FEATURE_ENV "UAM_FEATURE_WEBHOOKS=${UAM_FEATURE_WEBHOOKS}")

# Opt-in external VCS adapters (#522, decided by David on 2026-12-13): registration and approval in Settings, and
# read-only use of an allowed adapter in the commit panel. Off by default, so leaving it off does not make a build
# restricted; a target without the definition compiles it as off.
option(UAM_ENABLE_VCS_ADAPTERS "Enable external VCS adapter registration." OFF)
if(UAM_ENABLE_VCS_ADAPTERS)
  set(UAM_FEATURE_VCS_ADAPTERS 1)
else()
  set(UAM_FEATURE_VCS_ADAPTERS 0)
endif()
list(APPEND UAM_FEATURE_DEFINITIONS "UAM_ENABLE_VCS_ADAPTERS=${UAM_FEATURE_VCS_ADAPTERS}")
list(APPEND UAM_UI_FEATURE_ENV "UAM_FEATURE_VCS_ADAPTERS=${UAM_FEATURE_VCS_ADAPTERS}")

if(UAM_ENABLED_PROVIDER_COUNT EQUAL 0)
  message(FATAL_ERROR "At least one provider runtime must be enabled.")
endif()
