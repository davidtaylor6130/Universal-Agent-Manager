# YOLO

YOLO automatically approves permission requests through the least restrictive behaviour supported by the selected runtime. It is the deliberately dangerous choice and must be identifiable as such. It cannot override OS restrictions, managed policy, a read-only agent, an agent file's [command limits](permissions.md#agent-command-limits) or Plan mode, and UAM must not claim it can force a provider to perform a capability the provider does not expose. Enabling [Computer Use](../../computer-use.md) and each application it uses still wait for the user's Allow or Deny, including under YOLO.

YOLO is the only level with no rule checks. [Permission rules](rules.md), the user's own ask and deny rules and the built-in rule that holds [remote commits](permissions.md#remote-commits) such as `git push` or an SVN commit, do not apply, so YOLO approves those requests like any other (David, 2026-12-01). “Everything goes” covers permission rules and approval prompts only: a custom agent file's workspace access and the [captured read-only ceilings](permissions.md#captured-read-restrictions) of read-only agents, goal-review turns and Plan still hold under YOLO, so a read-only agent's write request is still refused.

[All permission modes](permissions.md).
