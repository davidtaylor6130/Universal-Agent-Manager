import SwiftUI

struct PendingInputView: View
{
    @Environment(MobileAppModel.self) private var model
    let chat: MobileChat
    @State private var expanded = true
    @State private var selected: [String: Set<String>] = [:]
    @State private var freeText: [String: String] = [:]

    var body: some View
    {
        let permission = chat.runtime.object("pendingPermission")
        let input = chat.runtime.object("pendingUserInput")
        let originContextID = model.draftContextID
        let originChatID = chat.id
        let permissionRequestID = permission.text("requestId")
        let inputRequestID = input.text("requestId")
        VStack(alignment: .leading, spacing: 12)
        {
            DisclosureGroup(isExpanded: $expanded)
            {
                ScrollView
                {
                    VStack(alignment: .leading, spacing: 12)
                    {
                        if !permission.isEmpty
                        {
                            Text(permission.text("title", "Permission requested")).font(.subheadline.weight(.medium))
                            if !permission.text("content").isEmpty
                            { Text(permission.text("content")).font(.uamMono(12, relativeTo: .caption)).textSelection(.enabled) }
                            // Computer Use is allowed or denied only on the computer it controls.
                            if permission.flag("desktopOnly")
                            { Text("Answer it on the computer.").font(.caption).foregroundStyle(.secondary) }
                            ForEach(permission.flag("desktopOnly") ? [] : permission.objects("options"), id: \.selfID) { option in
                                Button(option.text("name", option.text("id")))
                                {
                                    Task
                                    {
                                        guard model.draftContextID == originContextID, model.activeChatID == originChatID,
                                              !permissionRequestID.isEmpty, let current = model.chat,
                                              current.id == originChatID,
                                              current.runtime.object("pendingPermission").text("requestId") == permissionRequestID else { return }
                                        await model.perform("resolveAcpPermission", ["chatId": originChatID, "requestId": permissionRequestID, "optionId": option.text("id")])
                                    }
                                }.buttonStyle(.bordered).frame(maxWidth: .infinity, alignment: .leading)
                                    .disabled(model.busyActions.contains("resolveAcpPermission"))
                            }
                        }
                        if !input.object("secretRequest").isEmpty
                        { SecretRequestView(input: input, chatID: originChatID, contextID: originContextID).id(input.text("requestId")) }
                        else if !input.isEmpty
                        {
                            ForEach(input.objects("questions"), id: \.selfID) { question in questionView(question) }
                            // Computer Use is allowed or denied only on the computer it controls.
                            if desktopOnly(input)
                            { Text("Answer it on the computer.").font(.caption).foregroundStyle(.secondary) }
                            else
                            {
                                Button("Send answer")
                                {
                                    var answers: [String: [String]] = [:]
                                    for question in input.objects("questions")
                                    {
                                        let id = question.text("id")
                                        var values = Array(selected[id] ?? []).sorted()
                                        if let text = freeText[id]?.trimmingCharacters(in: .whitespacesAndNewlines), !text.isEmpty { values.append(text) }
                                        answers[id] = values
                                    }
                                    send(answers, chatID: originChatID, requestID: inputRequestID, contextID: originContextID)
                                }.buttonStyle(.borderedProminent).disabled(!canAnswer(input) || model.busyActions.contains("resolveAcpUserInput"))
                                // An MCP server's form may be refused as a whole; no field can use this id.
                                if input.flag("canDecline")
                                {
                                    Button("Decline") { send(["mcp:action": ["Decline"]], chatID: originChatID, requestID: inputRequestID, contextID: originContextID) }
                                        .buttonStyle(.bordered).disabled(model.busyActions.contains("resolveAcpUserInput"))
                                }
                            }
                        }
                    }.padding(.top, 10)
                }.frame(maxHeight: 270)
            } label: {
                Label("Your input is needed", systemImage: "hand.raised").font(.subheadline.weight(.medium))
            }
        }.padding(15).background(UAMTheme.surface, in: .rect(cornerRadius: UAMTheme.Radius.xl))
            .id(permission.text("requestId", input.text("requestId")))
    }

    private func send(_ answers: [String: [String]], chatID: String, requestID: String, contextID: String)
    {
        Task
        {
            guard model.draftContextID == contextID, model.activeChatID == chatID, !requestID.isEmpty,
                  let current = model.chat, current.id == chatID,
                  current.runtime.object("pendingUserInput").text("requestId") == requestID else { return }
            await model.perform("resolveAcpUserInput", ["chatId": chatID, "requestId": requestID, "answers": answers])
        }
    }

    private func desktopOnly(_ input: WireObject) -> Bool
    {
        input.flag("desktopOnly") || input.objects("questions").contains { $0.text("id") == "computerUse" }
    }

    private func canAnswer(_ input: WireObject) -> Bool
    {
        input.objects("questions").allSatisfy { question in
            let id = question.text("id")
            return !(selected[id] ?? []).isEmpty || !(freeText[id] ?? "").trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
        }
    }

    @ViewBuilder private func questionView(_ question: WireObject) -> some View
    {
        let id = question.text("id")
        Text(question.text("question")).font(.subheadline)
        ForEach(id == "computerUse" ? [] : question.objects("options"), id: \.optionLabel) { option in
            let label = option.text("label")
            Button
            {
                var choices = selected[id] ?? []
                if choices.contains(label) { choices.remove(label) }
                else if question.flag("isMultiple") { choices.insert(label) }
                else { choices = [label]; freeText[id] = "" }
                selected[id] = choices
            } label: {
                HStack(alignment: .top, spacing: 9)
                {
                    Image(systemName: (selected[id] ?? []).contains(label) ? "checkmark.circle.fill" : "circle")
                    VStack(alignment: .leading, spacing: 4)
                    {
                        Text(label)
                        if !option.text("description").isEmpty { Text(option.text("description")).font(.caption).foregroundStyle(.secondary) }
                    }
                }.font(.subheadline).frame(maxWidth: .infinity, alignment: .leading).padding(.vertical, 5)
            }.buttonStyle(.plain)
        }
        if question.objects("options").isEmpty || question.flag("isOther")
        {
            let binding = Binding(get: { freeText[id] ?? "" }, set: { freeText[id] = $0; if !question.flag("isMultiple") { selected[id] = [] } })
            if question.flag("isSecret") { SecureField("Your answer", text: binding).textFieldStyle(.roundedBorder) }
            else { TextField("Your answer", text: binding, axis: .vertical).textFieldStyle(.roundedBorder).lineLimit(1...5) }
        }
    }
}

/// An agent's secret request. The typed value lives only in this field and the outgoing request.
private struct SecretRequestView: View
{
    @Environment(MobileAppModel.self) private var model
    let input: WireObject
    let chatID: String
    let contextID: String
    @State private var value = ""

    var body: some View
    {
        let request = input.object("secretRequest")
        let provider = request.text("provider", "The agent")
        let needsAllow = request.flag("planOptIn")
        let entry = !needsAllow && model.canEnterSecrets
        let busy = model.busyActions.contains("resolveAcpUserInput") || model.busyActions.contains("submitSecretRequest")
        Text(needsAllow ? "\(provider) asks for a secret in Plan mode" : "\(provider) asks for a secret").font(.subheadline.weight(.medium))
        Text(request.text("label")).font(.subheadline).textSelection(.enabled)
        if !request.text("reason").isEmpty { Text("\(provider): \(request.text("reason"))").font(.caption).foregroundStyle(.secondary) }
        if needsAllow { note("Plan mode doesn't allow secrets. Allow this one request to show the field; the mode stays Plan.") }
        else if entry
        {
            SecureField(request.text("placeholder").isEmpty ? "Secret" : request.text("placeholder"), text: $value).textFieldStyle(.roundedBorder)
                .textInputAutocapitalization(.never).autocorrectionDisabled().submitLabel(.send).onSubmit(submit).disabled(busy)
                .accessibilityLabel(request.text("label")).accessibilityIdentifier("secretField")
            if !value.isEmpty, value.count < 6 { note("Values under 6 characters can't be hidden if the agent prints them.") }
            note("Sent over this phone’s verified HTTPS connection to \(destination(request)). The agent gets a file path, never the value.")
        }
        else { note("Enter it on the computer.") }
        HStack(spacing: 10)
        {
            Button("Decline") { answer(allow: false) }.buttonStyle(.bordered).disabled(busy).accessibilityIdentifier("declineSecret")
            if needsAllow
            { Button("Allow once") { answer(allow: true) }.buttonStyle(.borderedProminent).disabled(busy).accessibilityIdentifier("allowSecretOnce") }
            else if entry
            { Button("Submit", action: submit).buttonStyle(.borderedProminent).disabled(value.isEmpty || busy || !model.connected).accessibilityIdentifier("submitSecret") }
        }.controlSize(.large)
    }

    private func note(_ text: String) -> some View
    { Text(text).font(.caption).foregroundStyle(.secondary).fixedSize(horizontal: false, vertical: true) }

    /// The paired address is named because a computer chooses its own display name.
    private func destination(_ request: WireObject) -> String
    {
        let computer = model.connection.map { connection in URL(string: connection.address)?.host.map { "\(connection.name) (\($0))" } ?? connection.name } ?? "your computer"
        let host = request.object("host").text("name")
        return host.isEmpty ? computer : "\(computer), then on to \(host)"
    }

    private func submit()
    {
        let typed = value
        Task
        {
            // A failed delivery keeps the entry for another try.
            if await model.submitSecret(typed, chatID: chatID, contextID: contextID, requestID: input.text("requestId")) { value = "" }
        }
    }

    private func answer(allow: Bool)
    { Task { await model.answerSecretRequest(allow: allow, chatID: chatID, contextID: contextID, requestID: input.text("requestId")) } }
}

private extension Dictionary where Key == String, Value == Any
{
    var optionLabel: String { text("label") }
}
