# Memory policies

Memory policies define whether UAM may recall existing knowledge and create new memories. Default inherits the applicable app/provider policy; it is not a fixed creation level. Off blocks future recall and AI extraction; Read Only permits recall without extraction. Strict Creation saves only critical, high-confidence candidates, Balanced Creation saves useful medium/high-confidence candidates, and Remember Everything admits every valid non-sensitive candidate rather than indiscriminately saving raw conversation. All creation modes retain ownership, validation and sensitive-data checks. An explicit chat selection survives provider switching; inherited selections follow the destination defaults. No mode retracts memory already included in a provider conversation.

## Which level applies to a chat

A chat uses its own level when it has one. A chat left on Default uses its provider's policy, then the default memory level in [Memory settings](memory.md).

- **Imported chats** keep the memory level saved with them. When an import carries none, which includes every native provider session, the chat starts on Default.
- **Sub-agent chats** follow the chat that started them, including changes made to it later. A sub-agent chat that appears in the chat list can be given a level of its own; until then it follows its parent. If the parent has been deleted, a hidden sub-agent chat creates memories only while the settings also allow it.
- **Separate chats made from another chat**, such as a branch or a chat an agent starts, begin with the level that applied to the original chat.
- **Read-only history** neither recalls nor creates memories.

Off means that no text from the chat goes to a memory worker, for automatic and manual scans alike. If a scan of the chat is already running when memory is turned off, UAM stops it and saves nothing from it.

The composer, its Memory menu, `/memory` and Settings show the level that applies now. For a chat on Default they name it, for example “Default (Off)”, because the parent chat or the provider's policy can differ from the app's default.

[Memory settings](memory.md) · [Memory store](../memory/store.md) · [Scanning](../memory/scanning.md).
