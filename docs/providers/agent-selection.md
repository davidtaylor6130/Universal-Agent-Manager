# Agent selection

An agent selects the instructions, approved skills and execution constraints for a chat; it is not merely a model label. UAM supplies its own shared agent definitions and maps them to native provider mechanisms when suitable. The chosen agent must follow the request through startup and recovery, and a provider-specific restriction must not be silently weakened when changing provider or environment.

[Agents](../settings/central-setup/agents.md).

The desktop chat agent pickers also list delegate-only agents, after the chat agents and marked with a Delegate-only badge, so an imported helper is visible; they cannot be chosen as the chat's agent, and the backend refuses them if requested. Build/Plan/native provider modes and custom UAM agents retain their distinct restrictions. Provider-native features keep Build and Plan available. A selected custom agent needs **Prefer UAM** so its instructions and limits apply. Selecting a next-turn agent while work is active must bind that choice to the queued/authored request rather than mutate an already running turn.

CLI View carries a custom agent's captured instructions into the native CLI at startup, through Central Setup when it applies and otherwise through a provider-native instruction route. A provider that cannot take them refuses CLI View for that agent with a one-line message; it never starts the agent without its role. CLI View, the provider-native feature preference and providers that can run commands without asking UAM refuse an agent with [command limits](../settings/central-setup/agents.md#command-limits) the same way.

Built-in Build and Plan support shared UAM delegation under the [agent definition agreement](../settings/central-setup/agents.md#built-in-delegation); native execution and environment restrictions still apply.

## Custom agent limits

A custom agent's skills and delegates lists are a ceiling in every permission mode, YOLO included; YOLO removes only approval checks and permission rules. They govern UAM's skills and delegation and also the provider's own skill, subagent and workflow tools, so for a custom agent UAM switches those off at launch and approved skills and delegates reach it through UAM. The [command-limited Copilot route](../settings/central-setup/agents.md#command-limits) also disables UAM tools, so those sessions cannot request skills or delegate. Build and Plan have no lists and keep the provider's own tools.

| Provider | Chat | CLI View |
| --- | --- | --- |
| Claude Code, Codex, Copilot | Starts with the limits, locally and over SSH | Starts with the limits, locally and over SSH |
| OpenCode, Gemini, Antigravity, Custom ACP | Refused | Refused |

Where UAM has no confirmed way to hold the lists, it refuses to start the agent with one plain sentence naming the provider, rather than starting it with wider limits. Delegating to a custom agent on such a provider is refused before a child is created. Live provider verification of every row is pending; the provider checklists record each route.

The limits are fixed when the provider process starts. When the next message needs a different custom agent, an edited definition of the same one, or a change between a custom agent and Build or Plan, UAM restarts the provider process and resumes the conversation before sending it; changing between Build and Plan needs no restart for this. A running turn keeps the agent it started with, so a steer message for another agent is refused with the advice to queue it. A reattached SSH process keeps the agent policy saved with that process, even if the chat's selection has since changed. Older processes with no saved policy can finish the current turn. Skills and new delegation stay unavailable until a fresh launch captures the policy. Managed children retain their saved run policy. Finish or exit a running provider session in CLI View before changing to or from a custom agent so the terminal retains any unsent input.
