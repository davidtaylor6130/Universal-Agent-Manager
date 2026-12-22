# Getting started guide

The Getting started guide tells someone new what UAM changes, what it leaves alone and where permissions come from. It opens by itself on a first run, meaning a data folder with no settings file yet, and stays due until it is closed once; people who already used UAM before the guide existed are not interrupted. Got it, the close button, Escape and a click outside all skip it, and choosing one of its Settings links closes it too. **Settings › About › Getting started guide** opens it again at any time. When closing it cannot be saved, it stays closed for this run, one app notice says so and it opens again at the next start. The startup questions about [existing provider history](../chat/native-imports.md) and chats from an earlier version wait until a first-run guide, and the Settings page one of its links opened, are closed, so dialogs never stack.

The guide says, in this order:

- Provider settings come first and UAM fills the gaps. UAM does not edit a provider's sign-in, settings files or saved rules, and chats normally follow them.
- What is chosen in UAM (model, permission level, agent and [Central Setup](../settings/central-setup/central-setup.md)) applies only to chats run in UAM. Plan and read-only agents start with [tighter limits](../providers/permissions/permissions.md#launch-ceilings), which can leave out some provider settings.
- The chat's [permission level](../providers/permissions/permissions.md) decides when UAM asks, [permission rules](../providers/permissions/rules.md) can make a command ask or block it at every level except YOLO while allow rules only take effect in AI Review, and a provider can act on its own saved rules without asking UAM.
- [Saved Codex rules](../providers/permissions/permissions.md#saved-codex-rules) can run commands in Plan, read-only agents and goal reviews. A build without Codex leaves this warning out.
- Links to the Agents, Providers, Permission rules and Central setup pages in Settings.

It is a desktop guide for macOS and Windows; the phone app does not show it. **Implementation: Implemented**, with native settings and UI tests; checks in the packaged macOS and Windows apps and user acceptance remain pending.

[Navigation](navigation.md) · [About settings](../settings/about.md) · [Dialog and settings primitives](../ui/primitives.md) · [Source](../../UI-V2/src/components/modals/GettingStartedGuide.tsx).
