/** What rules saved in Codex can do and where they are kept, for Permission rules and first-time setup. */
export function SavedCodexRulesText() {
  return <>
    <p className="text-sm">If a rule saved in Codex allows a command, Codex can run it without asking and outside its read-only limits. This includes Plan, read-only agents and goal reviews. The command could change files or use the network, and permission rules in UAM cannot stop it.</p>
    <p className="text-sm">Codex keeps these rules in <code>.codex/rules</code>, in your home folder and in projects you trust. UAM does not edit them. Remove a rule there to stop it.</p>
  </>
}
