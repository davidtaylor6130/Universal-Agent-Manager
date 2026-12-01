# Agent selection

An agent selects the instructions, approved skills and execution constraints for a chat; it is not merely a model label. UAM supplies its own shared agent definitions and maps them to native provider mechanisms when suitable. The chosen agent must follow the request through startup and recovery, and a provider-specific restriction must not be silently weakened when changing provider or environment.

[Agents](../settings/central-setup/agents.md).

The desktop chat agent pickers also list delegate-only agents, after the chat agents and marked with a Delegate-only badge, so an imported helper is visible; they cannot be chosen as the chat's agent, and the backend refuses them if requested. Build/Plan/native provider modes and custom UAM agents retain their distinct restrictions. Choosing provider-native features for a provider keeps a Plan or read-only agent's read ceiling. Selecting a next-turn agent while work is active must bind that choice to the queued/authored request rather than mutate an already running turn.

CLI View carries a custom agent's captured instructions into the native CLI at startup, through Central Setup when it applies and otherwise through a provider-native instruction route. A provider that cannot take them refuses CLI View for that agent with a one-line message; it never starts the agent without its role.

Built-in Build and Plan support shared UAM delegation under the [agent definition agreement](../settings/central-setup/agents.md#built-in-delegation); native execution and environment restrictions still apply.

## Custom agent limits

A custom agent's skills and delegates lists are a ceiling in every permission mode, YOLO included; YOLO removes only approval checks and permission rules. They govern UAM's skills and delegation and also the provider's own skill and subagent tools, so for a custom agent UAM switches those off at launch (OpenCode's local agent adapter keeps the approved skill names) and approved skills and delegates reach it through UAM. Claude Code, Codex, Gemini and Copilot do this in Chat and CLI View, locally and over SSH; OpenCode does it only in local Chat. Where a route cannot, UAM refuses to start the agent with one plain sentence naming the provider, rather than starting it with wider limits: Antigravity, and OpenCode over SSH, under Central Setup or in CLI View. Build and Plan have no lists and keep provider-native skills and subagents. The provider checklists record each route.
