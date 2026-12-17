import SwiftUI

/// Model metadata lookups shared by Chat settings and the composer's icon menus.
extension MobileAppModel
{
    func modelMetadata(_ chat: MobileChat) -> WireObject
    {
        let id = chat.modelID.isEmpty ? chat.runtime.text("currentModelId") : chat.modelID
        return chatModels(chat).first { $0.text("id") == id } ?? [:]
    }

    func reasoningChoices(_ chat: MobileChat) -> [String]
    {
        modelMetadata(chat)["supportedReasoningEfforts"] as? [String] ?? []
    }

    /// The chat's own runtime models first, then the provider/host/workspace catalogue, without duplicates.
    func chatModels(_ chat: MobileChat) -> [WireObject]
    {
        var seen = Set<String>()
        return (chat.runtime.objects("availableModels") + catalogModels(providerID: chat.providerID, hostID: chat.hostID, workspace: chat.raw.text("workspaceDirectory")))
            .filter { seen.insert($0.text("id")).inserted }
    }

    func showsReasoning(_ chat: MobileChat) -> Bool
    {
        chat.providerID.contains("codex") || chat.providerID.contains("copilot") || !reasoningChoices(chat).isEmpty
    }
}

/// The composer mode word ("Build"): the chat's UAM agent. Tapping it opens the agent menu.
struct ComposerModeWord: View
{
    @Environment(MobileAppModel.self) private var model
    let chat: MobileChat
    let agents: [WireObject]

    var body: some View
    {
        let current = chat.raw.text("uamAgentId", "build")
        Menu
        {
            Section("Agent")
            {
                ForEach(agents, id: \.selfID) { agent in
                    let id = agent.text("id")
                    Button { Task { await model.perform("setChatUamAgent", ["chatId": chat.id, "agentId": id]) } } label: {
                        if id == current { Label(id.capitalized, systemImage: "checkmark") } else { Text(id.capitalized) }
                    }
                }
            }
        } label: {
            Text(current.capitalized).font(.subheadline.weight(.semibold)).foregroundStyle(UAMTheme.accent)
                .frame(minHeight: 44).contentShape(.rect)
        }
        .disabled(chat.readOnly || model.busyActions.contains("setChatUamAgent"))
        .accessibilityLabel("Agent").accessibilityValue(current.capitalized).accessibilityIdentifier("composerAgent")
    }
}

/// Icon-only composer controls. Each opens a menu with the chat's real options (progressive disclosure).
/// Icons appear only when this computer advertises the matching companion action.
struct ChatComposerControls: View
{
    @Environment(MobileAppModel.self) private var model
    let chat: MobileChat
    var onModels: () -> Void

    var body: some View
    {
        let modes = chat.runtime.objects("availableModes")
        let modelLocked = chat.processing || chat.readOnly || !model.connected
        if !modes.isEmpty, model.supports("setChatApprovalMode")
        {
            let current = chat.runtime.text("currentModeId", chat.raw.text("approvalMode"))
            Menu
            {
                Section("Permissions")
                {
                    ForEach(modes, id: \.selfID) { mode in
                        let id = mode.text("id")
                        Button { Task { await model.perform("setChatApprovalMode", ["chatId": chat.id, "modeId": id]) } } label: {
                            if id == current { Label(mode.text("name", id), systemImage: "checkmark") } else { Text(mode.text("name", id)) }
                        }.disabled(chat.processing || chat.readOnly)
                    }
                }
            } label: { ComposerIcon(symbol: "checkmark.shield") }
                .accessibilityLabel("Permissions").accessibilityValue(modes.first { $0.text("id") == current }?.text("name", current) ?? current)
                .accessibilityIdentifier("composerPermissions").tint(Color.secondary)
        }
        if model.supports("setChatMemoryEnabled")
        {
            let enabled = chat.raw.flag("memoryEnabled")
            Menu
            {
                Section("Durable memory")
                {
                    ForEach([true, false], id: \.self) { value in
                        Button { Task { await model.perform("setChatMemoryEnabled", ["chatId": chat.id, "enabled": value]) } } label: {
                            if value == enabled { Label(value ? "On" : "Off", systemImage: "checkmark") } else { Text(value ? "On" : "Off") }
                        }.disabled(chat.readOnly || model.busyActions.contains("setChatMemoryEnabled"))
                    }
                }
            } label: { ComposerIcon(symbol: "brain", on: enabled) }
                .accessibilityLabel("Durable memory").accessibilityValue(enabled ? "On" : "Off")
                .accessibilityIdentifier("composerMemory").tint(Color.secondary)
        }
        if model.showsReasoning(chat), model.supports("setChatCodexOptions")
        {
            let current = chat.raw.text("reasoningEffort")
            Menu
            {
                Section("Reasoning")
                {
                    Button { setReasoning("") } label: {
                        if current.isEmpty { Label("Provider default", systemImage: "checkmark") } else { Text("Provider default") }
                    }.disabled(modelLocked)
                    ForEach(model.reasoningChoices(chat), id: \.self) { value in
                        Button { setReasoning(value) } label: {
                            if value == current { Label(value.capitalized, systemImage: "checkmark") } else { Text(value.capitalized) }
                        }.disabled(modelLocked)
                    }
                }
            } label: { ComposerIcon(symbol: "gauge.with.dots.needle.33percent") }
                .accessibilityLabel("Reasoning").accessibilityValue(current.isEmpty ? "Provider default" : current.capitalized)
                .accessibilityIdentifier("composerReasoning").tint(Color.secondary)
        }
        let currentModel = chat.runtime.text("currentModelId", chat.modelID)
        Menu
        {
            Section(providerName(chat.providerID))
            {
                if model.supports("setChatModel")
                {
                    ForEach(model.chatModels(chat), id: \.selfID) { item in
                        let id = item.text("id")
                        Button { setModel(id) } label: {
                            if id == currentModel { Label(item.text("name", id), systemImage: "checkmark") } else { Text(item.text("name", id)) }
                        }.disabled(modelLocked)
                    }
                }
            }
            Button("Provider and model settings", systemImage: "slider.horizontal.3", action: onModels)
        } label: { ComposerIcon { ProviderMark(id: chat.providerID, size: 21) } }
            .accessibilityLabel("Model").accessibilityValue(providerName(chat.providerID) + ", " + shortModelName(currentModel))
            .accessibilityIdentifier("composerModel").tint(Color.secondary)
    }

    private func setReasoning(_ effort: String)
    {
        Task
        {
            await model.performChatModelSetting("setChatCodexOptions", chatID: chat.id, contextID: model.draftContextID,
                values: ["reasoningEffort": effort, "serviceTier": chat.raw.text("serviceTier"), "serviceTierExplicit": chat.raw.flag("serviceTierExplicit")],
                expectedProviderID: chat.providerID, expectedModelID: chat.modelID, expectedContext: chat.modelSettingsContext)
        }
    }

    private func setModel(_ id: String)
    {
        guard id != chat.modelID else { return }
        Task
        {
            await model.performChatModelSetting("setChatModel", chatID: chat.id, contextID: model.draftContextID, values: ["modelId": id],
                expectedProviderID: chat.providerID, expectedModelID: chat.modelID, expectedContext: chat.modelSettingsContext)
        }
    }
}

/// A 40-point square composer icon inside a 44-point hit area, with an optional accent on-dot.
struct ComposerIcon<Icon: View>: View
{
    var on = false
    @ViewBuilder var icon: Icon

    var body: some View
    {
        icon.foregroundStyle(.secondary)
            .frame(width: 32, height: 32)
            .overlay(alignment: .topTrailing)
            { if on { Circle().fill(UAMTheme.accent).frame(width: 5, height: 5).padding(4).accessibilityHidden(true) } }
            .frame(width: 44, height: 44).contentShape(.rect(cornerRadius: UAMTheme.Radius.md))
    }
}

extension ComposerIcon where Icon == AnyView
{
    init(symbol: String, on: Bool = false)
    {
        self.on = on
        self.icon = AnyView(Image(systemName: symbol).font(.system(size: 17)))
    }
}
