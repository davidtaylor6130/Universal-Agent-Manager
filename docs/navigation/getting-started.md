# Getting started guide

The Getting started guide tells someone new what UAM changes, what it leaves alone and where permissions come from. It opens by itself on a first run, meaning a data folder with no settings file yet, and stays due until it is closed once; people who already used UAM before the guide existed are not interrupted. Got it, the close button, Escape and a click outside all skip it, and choosing one of its Settings links closes it too. **Settings › About › Getting started guide** opens it again at any time. When closing it cannot be saved, it stays closed for this run, one app notice says so and it opens again at the next start. The startup questions about [existing provider history](../chat/native-imports.md) and chats from an earlier version wait until a first-run guide, and the Settings page one of its links opened, are closed, so dialogs never stack.

The guide uses short, plain sentences for someone who has never opened UAM and shows, in this order:

- **Set up:** links to the Agents, Providers, Permission rules and Central setup pages in Settings. They come first so they are on screen even in a small window.
- **Your settings:** each AI tool's own sign-in and settings come first and UAM does not edit them; what is chosen in UAM fills the gaps, for chats run in UAM only. Plan and read-only agents start with [tighter limits](../providers/permissions/permissions.md#launch-ceilings), which can leave out some provider settings; the guide leaves that detail to this page.
- **Permissions:** the chat's [permission level](../providers/permissions/permissions.md) decides when UAM asks, and a provider can act on its own saved rules without asking UAM. A warning says commands already allowed in Codex can run without asking, even in a chat that should only read. **Learn more** opens Permission rules, where [Saved Codex rules](../providers/permissions/permissions.md#saved-codex-rules) has the detail. A build without Codex leaves out both.

It is a desktop guide for macOS and Windows; the phone app does not show it. **Implementation: Implemented**, with native settings and UI tests; checks in the packaged macOS and Windows apps and user acceptance remain pending.

[Navigation](navigation.md) · [About settings](../settings/about.md) · [Dialog and settings primitives](../ui/primitives.md) · [Source](../../UI-V2/src/components/modals/GettingStartedGuide.tsx).
