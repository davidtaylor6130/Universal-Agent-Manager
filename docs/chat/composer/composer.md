# Composer

The composer is the place to prepare and send input for the current chat, with its provider, model, agent, permissions and supported reasoning or speed choices. Draft content and context belong to the selected chat. Empty new chats centre the composer; after the first send it moves into the normal transcript layout. Controls must reflect actual capabilities and retained drafts must survive recoverable errors.

The bottom bar's account-allowance control is a decorative [UsageGauge](../../ui/primitives.md) without a separate bar or text, in a 26px-high composer action with the shared focus ring: its needle points at the most-used session-reported window, and unavailable, mismatched-provider and credit-only allowances show the neutral arc. States the label carries also show without colour: cached snapshots (including credit-only ones) add a history mark without dimming the current segment, and credit-only allowances add an infinity mark when unlimited or a coins mark otherwise. Its accessible name keeps the `Account allowance: …% remaining` (or Cached/Unlimited/Unavailable) wording, and its tooltip keeps per-window remaining percentages and reset times. The composer gauge colours only the equal-third segment holding the value, unlike the Limits page's 80%/95% thresholds. [Account allowances](../../usage/allowances.md) own the data rules.

Composer controls live in its bottom bar and its tabs (see [terminology](../../ui/interaction.md)); actions are typed with `/` for commands and skills and `@` for context references rather than added as rows of buttons above the input.

A confirmed send clears only the submitted draft and resources, including when the chat was switched or remounted while acknowledgement was pending; newer text and resources remain. An unconfirmed send retains the draft so its saved state can be checked before retrying.

Typing stays responsive while agents stream: a keystroke re-renders only the composer input, and streamed transcript updates do not re-render that input. The rest of the chat view re-renders for typing only when what it shows changes, such as Send becoming available, the Draft marker, a `/` command palette or an `@` reference list.

- [Attachments](attachments.md)
- [Voice input](voice-input.md)
- [Workspace actions](workspace-actions.md)
- [Sending and queues](../sending.md)
- [Models](../../providers/models.md) and [permissions](../../providers/permissions/permissions.md)

[Commands and completions](commands.md) · [Architect + worker](../architect-worker.md).
