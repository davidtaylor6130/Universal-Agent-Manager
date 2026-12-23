/// <reference types="vite/client" />

declare module '*.svg' {
  const src: string
  export default src
}

declare const __UAM_FEATURE_COMPUTER_USE__: boolean
declare const __UAM_FEATURE_SSH__: boolean
declare const __UAM_FEATURE_MOBILE_COMPANION__: boolean
declare const __UAM_FEATURE_GEMINI__: boolean
declare const __UAM_FEATURE_CODEX__: boolean
declare const __UAM_FEATURE_CLAUDE__: boolean
declare const __UAM_FEATURE_OPENCODE__: boolean
declare const __UAM_FEATURE_COPILOT__: boolean
declare const __UAM_FEATURE_ANTIGRAVITY__: boolean
declare const __UAM_FEATURE_CUSTOM_ACP__: boolean
declare const __UAM_FEATURE_WEBHOOKS__: boolean
declare const __UAM_FEATURE_VCS_ADAPTERS__: boolean
