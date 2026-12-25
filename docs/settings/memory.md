# Memory settings

Memory settings control extraction, recall, storage, worker selection and budgets for UAM’s [durable memory](../memory/memory.md). Off prevents future recall and AI extraction; Read Only allows recall but prevents AI extraction. App, provider, parent-chat and explicit chat choices must follow [which level applies to a chat](memory-policies.md#which-level-applies-to-a-chat), and switching provider preserves an explicit chat selection. Turning memory off cannot retract memory already included in an existing provider conversation.

[Memory store](../memory/store.md) · [Memory reference](../reference/architecture/durable-memory.md).

[Policy choices](memory-policies.md) · [Manual scans](../memory/scanning.md); Scan chats under Memory defaults opens the manual scan chooser.

[Worker bindings, idle delay, recall budget and last-run diagnostics](memory-workers.md).

The default memory level, this chat's memory, the idle delay, the recall budget and the memory workers are one draft: nothing changes until **Save memory settings**, and **Discard** brings back the saved values. A chat choice stays with the chat it was made for if another chat becomes the current one. Leaving the page or closing Settings with unsaved edits [asks first](../ui/settings.md#state-and-drafts). If a save fails, the edits that did not save stay on the page.

Memory-setting saves preserve newer requests while earlier writes settle. UAM confirms a save only from the native committed outcome. If a save request was not sent, UAM restores the latest accepted native display values for those fields, or their previous displayed or validated baseline when no update arrived, while retaining other unresolved edits. An ordinary native update can refresh this display fallback but cannot confirm a save or settle an unconfirmed draft. If a dispatched write cannot be confirmed, UAM retains the requested values as visibly unconfirmed drafts that may differ from the running app, without automatically retrying. On the Memory settings page those values count as unsaved: Save sends them again, and Discard drops them and shows the values UAM has saved. This warning remains visible in Settings across navigation and ordinary native refreshes until those drafts are settled. A later confirmed memory-settings snapshot settles older unconfirmed edits while preserving newer pending edits; a known refusal restores validated saved values. Ordinary native refreshes do not erase pending or unconfirmed edits.
