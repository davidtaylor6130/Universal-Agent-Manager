# Instructions

Instructions are the shared guidance supplied to provider sessions alongside the selected agent and applicable workspace guidance. Users can configure text and saved instruction-file paths, and edit configured files through the central editor. File saving must retain drafts on failure and reject conflicting external changes rather than overwriting them silently. Resource changes apply to future prepared sessions; nested workspace instruction behaviour still depends on the provider’s supported rules.

## When a file cannot be used

UAM does not start a provider while a configured instruction file or skill folder cannot be used. The chat, or CLI View when that is what was starting, shows one message that names the kind of file, its full path, the actual cause and what to do. For example, a file that has gone from a network share reads `Shared instruction file is missing: \\server\team\Agent.md. Restore it, or change the path in Settings > Central setup.`

Each cause has its own wording: the file is missing, its folder does not exist or its share or drive is not connected, this account has no permission, the path is or passes through a symbolic link (or a Windows junction), the path is a folder or a folder is a file, the file is larger than 2 MiB, or the system could not read it, with the system's reason.

The same wording covers shared skill folders and files, library skills, workspace AGENTS.md, host instruction files, files named in a Claude command (`--append-system-prompt-file`, `--mcp-config` and `--settings`), Gemini settings and the setup files UAM installs. A chat whose [agent](agents.md) file is missing or invalid names that file in the same way. This applies to every provider that receives the file.

SSH hosts can add host-specific instructions; [Remote Hosts](../remote-hosts.md) states where they fall relative to these instructions and the workspace AGENTS.md.

[Central Setup](central-setup.md).
