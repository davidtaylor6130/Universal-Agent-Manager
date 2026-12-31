# Composer

The composer is the place to prepare and send input for the current chat, with its provider, model, agent, permissions and supported reasoning or speed choices. Draft content and context belong to the selected chat. Empty new chats centre the composer; after the first send it moves into the normal transcript layout. Controls must reflect actual capabilities and retained drafts must survive recoverable errors.

The bottom bar's account-allowance control is a decorative [UsageGauge](../../ui/primitives.md) without a separate bar or text, in a 26px-high composer action with the shared focus ring: its needle points at the most-used window of the same account snapshot that Usage > Limits shows, and unavailable and credit-only allowances show the neutral arc. States the label carries also show without colour: cached snapshots (including credit-only ones) add a history mark without dimming the current segment, and credit-only allowances add an infinity mark when unlimited or a coins mark otherwise. Its accessible name keeps the `Account allowance: …% remaining` (or Cached/Unlimited/Reading/Unavailable) wording. Its tooltip names each window as Limits does with its remaining percentage and its reset in the same short words (`Resets in 2h`, then the weekday or date and time, or `Reset passed`), lists at most the four most used model allowances with the number left to see in Usage, and gives the reason when the account cannot be read. The composer gauge colours only the equal-third segment holding the value, unlike the Limits page's 80%/95% thresholds. [Account allowances](../../usage/allowances.md) own the data rules.

The input is a rich text input whose draft stays plain text; [inline skills](commands.md#inline-skills) owns how it draws and edits `/command` chips and [images in the text](attachments.md#images-in-the-text) how it does so for images. It grows with the draft up to 160px (112px in a narrow pane of a multi-pane layout) and then scrolls, keeping the caret in view after typing, a paste, undo or redo, the Left and Right arrow keys and a caret the app places; scrolling away from the caret with the wheel is left alone.

Composer controls live in its bottom bar and its tabs (see [terminology](../../ui/interaction.md)); actions are typed with `/` for commands and skills and `@` for context references rather than added as rows of buttons above the input.

A confirmed send clears only the submitted draft and resources, including when the chat was switched or remounted while acknowledgement was pending; newer text and resources remain. Deleting a chat deletes its draft too, also when typing had only just stopped. An unconfirmed send retains the draft so its saved state can be checked before retrying.

Typing stays responsive while agents stream: a keystroke re-renders only the composer input, and streamed transcript updates do not re-render that input. The rest of the chat view re-renders for typing only when what it shows changes: Send becoming available, the Draft marker, the caret standing on a `/` or `@` token (when a command palette or reference list can show), the draft becoming a local command that renames Send (`/compact`, `/side`, `/side-return`, `/side-dismiss`) and the first `/` appearing in the draft, which loads the skill library. A message typed after a leading skill token does not re-render it. Saving the draft after a pause in typing does not re-render it either.

- [Attachments](attachments.md)
- [Voice input](voice-input.md)
- [Workspace actions](workspace-actions.md)
- [Sending and queues](../sending.md)
- [Models](../../providers/models.md) and [permissions](../../providers/permissions/permissions.md)

[Commands and completions](commands.md) · [Architect + worker](../architect-worker.md).
