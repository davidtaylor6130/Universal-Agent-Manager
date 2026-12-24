import XCTest
import CryptoKit
import UAMKit
@testable import UAM

@MainActor final class MobileAppModelStateTests: XCTestCase
{
    @MainActor private final class Gate
    {
        struct Pending
        {
            let action: String
            let payload: WireObject
            let continuation: CheckedContinuation<Data, Never>
        }
        var calls: [Pending] = []
        var seenActions: [String] = []
        var heldActions: Set<String> = ["getChatMessages", "createSession", "renameSession"]

        func request(_ action: String, _ payload: WireObject) async -> WireObject
        {
            seenActions.append(action)
            if heldActions.contains(action)
            {
                let data: Data = await withCheckedContinuation { calls.append(.init(action: action, payload: payload, continuation: $0)) }
                return try! JSONSerialization.jsonObject(with: data) as! WireObject
            }
            if action == "getInitialState"
            { return ["chats": [["id": "a"], ["id": "b"]], "folders": [], "providers": [], "bootId": "test"] }
            return ["actions": []]
        }
        func release(_ index: Int, _ response: WireObject = [:])
        { calls[index].continuation.resume(returning: try! JSONSerialization.data(withJSONObject: response)) }
    }

    private func model(_ gate: Gate = Gate(), directory suppliedDirectory: URL? = nil, handler: MobileAppModel.RequestHandler? = nil) throws -> MobileAppModel
    {
        let suite = "uam-state-test-" + UUID().uuidString
        let preferences = try XCTUnwrap(UserDefaults(suiteName: suite))
        let directory = suppliedDirectory ?? FileManager.default.temporaryDirectory.appendingPathComponent(suite, isDirectory: true)
        addTeardownBlock { UserDefaults(suiteName: suite)?.removePersistentDomain(forName: suite); try? FileManager.default.removeItem(at: directory) }
        let model = MobileAppModel(preferences: preferences, draftStore: DraftStore(directory: directory), requestHandler: handler ?? gate.request)
        model.setForeground(false)
        model.activeConnectionID = "isolated-" + UUID().uuidString
        return model
    }

    private func waitForCalls(_ count: Int, _ gate: Gate) async
    {
        for _ in 0..<1000
        {
            if gate.calls.count >= count { return }
            await Task.yield()
        }
        XCTFail("Expected \(count) suspended local requests, observed \(gate.calls.count)")
    }

    private func page(_ id: String, _ text: String) -> WireObject
    { ["chatId": id, "startIndex": 0, "totalCount": 1, "messagesDigest": text, "messages": [["role": "assistant", "content": text]]] }

    private func nativeRoutingChat(lifetime: String = "owner") -> WireObject
    {
        ["id": "a", "providerId": "copilot-cli", "executionHostId": "local", "modelId": "auto",
         "acpSession": ["providerId": "copilot-cli", "protocolKind": "copilot-sdk", "sessionId": "native",
                        "running": true, "lifecycleState": "ready", "nativeModelOptions": ["autoRouting": [
                            "ownership": ["chatId": "a", "nativeSessionId": "native", "executionHostId": "local", "lifetime": lifetime],
                            "catalogStatus": "ready", "stateStatus": "ready", "eligibleTiers": ["present": true, "value": [
                                ["id": " Vendor/Fast:V2 ", "displayName": "Fast", "description": "", "type": "auto", "status": ["enabled": true]]]],
                            "providerDefault": ["present": false], "currentModel": ["present": true, "value": "auto"],
                            "effective": ["present": false], "pending": ["present": false], "activating": ["present": false],
                            "requestPending": false, "available": true, "disabledCode": "", "disabledReason": "", "lastError": "", "lastAckStatus": ""]]]]
    }

    func testCatalogModelsUseHostPlatformAndExactProviderWorkspaceScope() throws
    {
        let gate = Gate(), model = try model(gate)
        model.settings = ["executionHosts": [["id": "windows-main", "platform": "windows"], ["id": "linux-main", "platform": "linux"]]]
        model.catalogs = [
            ["providerId": "codex-cli", "executionHostId": "windows-main", "workspaceDirectory": "C:/Work/Project/", "availableModels": [["id": " Vendor/ExactCase:V2 "]]],
            ["providerId": "codex-cli", "executionHostId": "windows-main", "workspaceDirectory": "C:/Work/Other", "availableModels": [["id": "OtherWorkspace/Model"]]],
            ["providerId": "codex-cli", "executionHostId": "other-main", "workspaceDirectory": "C:/Work/Project", "availableModels": [["id": "OtherHost/Model"]]],
            ["providerId": "copilot-cli", "executionHostId": "windows-main", "workspaceDirectory": "C:/Work/Project", "availableModels": [["id": "OtherProvider/Model"]]],
            ["providerId": "codex-cli", "executionHostId": "linux-main", "workspaceDirectory": "/work/Project", "availableModels": [["id": "POSIX/Model"]]]
        ]
        XCTAssertEqual(model.catalogModels(providerID: "codex-cli", hostID: "windows-main", workspace: #"c:\work\project"#).map { $0.text("id") }, [" Vendor/ExactCase:V2 "])
        XCTAssertEqual(model.catalogModels(providerID: "codex-cli", hostID: "linux-main", workspace: "/work/Project/").map { $0.text("id") }, ["POSIX/Model"])
        XCTAssertTrue(model.catalogModels(providerID: "codex-cli", hostID: "linux-main", workspace: "/work/project").isEmpty)
        XCTAssertTrue(model.catalogModels(providerID: "codex-cli", hostID: "windows-main", workspace: "C:/Unrelated").isEmpty)
        XCTAssertTrue(gate.seenActions.isEmpty, "Catalogue matching neither requests nor authorizes mutations")
    }

    func testNativeModelOptionsRequireCapabilitiesAndCurrentOwnershipWithoutSending() async throws
    {
        let gate = Gate(), model = try model(gate)
        model.chats = [MobileChat(raw: nativeRoutingChat())]; model.activeChatID = "a"; model.connected = true
        let context = model.draftContextID, owner = try XCTUnwrap(model.chat?.nativeAutoRouting?.ownership)
        let unsupported = await model.requestNativeAutoRouting(.value(nil), ownership: owner, contextID: context)
        XCTAssertFalse(unsupported, "Old hosts cannot gain the new actions from the legacy fallback list")
        model.capabilities = ["actions": [["action": "setNativeModelOption"], ["action": "refreshNativeModelOptions"]]]
        model.chats = [MobileChat(raw: nativeRoutingChat(lifetime: "replacement"))]
        let replaced = await model.requestNativeAutoRouting(.value(nil), ownership: owner, contextID: context)
        XCTAssertFalse(replaced)
        model.chats = [MobileChat(raw: nativeRoutingChat())]; model.connected = false
        let disconnected = await model.requestNativeAutoRouting(.absent, ownership: owner, contextID: context)
        XCTAssertFalse(disconnected)
        model.connected = true
        model.busyActions.insert("refreshNativeModelOptions")
        let busy = await model.requestNativeAutoRouting(.value(nil), ownership: owner, contextID: context)
        XCTAssertFalse(busy)
        model.busyActions.removeAll()
        model.closeChat(); model.activeChatID = "a"
        let retired = await model.requestNativeAutoRouting(.value(nil), ownership: owner, contextID: context)
        XCTAssertFalse(retired)
        XCTAssertTrue(gate.seenActions.isEmpty, "Rejected targets must never reach the companion")
    }

    func testRetryingAnUneditedDraftReusesItsSendIdempotencyID() async throws
    {
        var ids: [String] = []
        let model = try model(handler: { action, payload in
            if action == "sendAcpPrompt"
            {
                ids.append(payload["sendIdempotencyId"] as? String ?? "")
                // The first two attempts lose their reply; the edited draft's send is acknowledged.
                if ids.count <= 2 { throw CompanionError.network(code: -1001) }
            }
            if action == "getInitialState" { return ["chats": [["id": "a", "providerId": "codex-cli"]], "folders": [], "bootId": "test", "settings": [:], "providers": []] }
            if action == "getChatMessages" { return ["chatId": "a", "startIndex": 0, "totalCount": 0, "messages": []] }
            return [:]
        })
        model.connected = true
        await model.refresh(force: true); model.activeChatID = "a"
        _ = await model.openChat("a")
        model.draft = ComposerDraft(text: "once")
        await model.sendDraft()
        XCTAssertEqual(model.draft.text, "once", "A lost reply keeps the draft")
        await model.sendDraft()
        XCTAssertEqual(ids.count, 2)
        XCTAssertFalse(ids[0].isEmpty)
        XCTAssertEqual(ids[0], ids[1], "Retrying the same unedited draft must let the computer recognise the duplicate")
        model.draft.text = "edited"
        await model.sendDraft()
        XCTAssertNotEqual(ids[2], ids[0], "An edited draft is a new message")
    }

    func testHeldUamControlAnswerShowsNoticeAndBlocksResendUntilItsInputEnds() async throws
    {
        var pending: WireObject = ["requestId": "uam-control:1", "questions": [["id": "computerUse"]]]
        var answers = 0
        let model = try model(handler: { action, _ in
            if action == "resolveAcpUserInput" { answers += 1; throw CompanionError.http(status: 428) }
            if action == "getInitialState" { return ["chats": [["id": "a", "acpSession": ["pendingUserInput": pending]]], "folders": [], "bootId": "test", "settings": [:], "providers": []] }
            return [:]
        })
        model.connected = true
        await model.refresh(force: true)
        let payload: WireObject = ["chatId": "a", "requestId": "uam-control:1", "answers": ["computerUse": ["Allow"]]]
        let key = MobileAppModel.confirmationKey("resolveAcpUserInput", payload)
        let ok = await model.perform("resolveAcpUserInput", payload)
        XCTAssertFalse(ok)
        XCTAssertEqual(model.error, CompanionError.http(status: 428).localizedDescription, "A held answer shows the computer's confirmation notice")
        XCTAssertTrue(model.isAwaitingDesktopConfirmation(key))
        XCTAssertFalse(model.isAwaitingDesktopConfirmation(key, now: .now.addingTimeInterval(MobileAppModel.desktopConfirmationSeconds + 1)), "The hold ends at the desktop's deadline")
        let resent = await model.perform("resolveAcpUserInput", payload)
        XCTAssertFalse(resent)
        XCTAssertEqual(answers, 1, "A held answer cannot queue a second confirmation")
        await model.refresh(force: true)
        XCTAssertTrue(model.isAwaitingDesktopConfirmation(key), "The hold survives while its input is still pending")
        pending = [:]
        await model.refresh(force: true)
        XCTAssertFalse(model.isAwaitingDesktopConfirmation(key), "The hold ends with its pending input")
    }

    /// One chat whose reply finishes while the phone has it open.
    @MainActor private final class ReplyFixture
    {
        var revision = ""
        var processing = false
        var readOnly = false
        var historyFailure: CompanionError?
        var acknowledgeFailure: CompanionError?
        var acknowledged: [String] = []
        func request(_ action: String, _ payload: WireObject) async throws -> WireObject
        {
            switch action
            {
            case "getInitialState":
                return ["chats": [["id": "a", "attentionRevision": revision, "importedReadOnly": readOnly, "acpSession": ["processing": processing]]], "folders": [], "bootId": "test", "settings": [:], "providers": []]
            case "getChatMessages":
                if let historyFailure { throw historyFailure }
                if payload.text("messagesDigest") == "digest" { return ["unchanged": true] }
                return ["chatId": "a", "startIndex": 0, "totalCount": 1, "messagesDigest": "digest", "messages": [["role": "assistant", "content": "Done"]]]
            case "acknowledgeChatAttention":
                acknowledged.append(payload.text("chatId") + ":" + payload.text("attentionRevision"))
                if let acknowledgeFailure { throw acknowledgeFailure }
                if payload.text("attentionRevision") == revision { revision = "" }
                return [:]
            default: return ["actions": [["action": "acknowledgeChatAttention"]]]
            }
        }
    }

    private func openReply(_ fixture: ReplyFixture) async throws -> MobileAppModel
    {
        let model = try model(handler: fixture.request)
        await model.refresh(force: true)
        model.setForeground(true)
        addTeardownBlock { @MainActor in model.setForeground(false) }
        // Settle the poll that starts in the foreground, so each step below is one read.
        await model.refresh(force: true)
        _ = await model.openChat("a")
        return model
    }

    func testReplyFinishingInTheOpenChatIsMarkedRead() async throws
    {
        let fixture = ReplyFixture()
        fixture.processing = true
        let model = try await openReply(fixture)
        fixture.revision = "running"
        await model.refresh(force: true)
        XCTAssertTrue(fixture.acknowledged.isEmpty, "A running turn has no finished reply to mark")
        fixture.processing = false; fixture.revision = "reply-1"
        await model.refresh(force: true)
        XCTAssertEqual(fixture.acknowledged, ["a:reply-1"], "Exactly the reply that was shown is marked read")
        fixture.acknowledgeFailure = .network(code: -1001); fixture.revision = "reply-2"
        await model.refresh()
        fixture.acknowledgeFailure = nil
        await model.refresh()
        XCTAssertEqual(fixture.acknowledged, ["a:reply-1", "a:reply-2", "a:reply-2"], "A lost acknowledgement is repeated, also when the transcript did not change")
    }

    func testUnseenReplyStaysUnread() async throws
    {
        let fixture = ReplyFixture(), model = try await openReply(fixture)
        fixture.revision = "reply"
        fixture.historyFailure = .network(code: -1001)
        await model.refresh(force: true)
        XCTAssertTrue(fixture.acknowledged.isEmpty, "A reply that could not be loaded was not seen")
        fixture.historyFailure = nil
        fixture.readOnly = true
        await model.refresh(force: true)
        XCTAssertTrue(fixture.acknowledged.isEmpty, "The computer refuses changes to a read-only chat, so none is sent on every poll")
        fixture.readOnly = false
        model.setForeground(false)
        await model.refresh(force: true)
        XCTAssertTrue(fixture.acknowledged.isEmpty, "A reply loaded in the background was not seen")
        model.closeChat()
        model.setForeground(true)
        await model.refresh(force: true)
        XCTAssertTrue(fixture.acknowledged.isEmpty, "A closed chat keeps its unread reply")
    }

    func testSecretIsSentOnceExactlyAsTypedOnlyOverAVerifiedConnection() async throws
    {
        var pending: WireObject = ["requestId": "uam-control:secret", "secretRequest": ["label": "GitHub token"]]
        var sent: [WireObject] = [], failure: CompanionError?
        let model = try model(handler: { action, payload in
            if action == "getInitialState" { return ["chats": [["id": "a", "acpSession": ["pendingUserInput": pending]]], "folders": [], "bootId": "test", "settings": [:], "providers": []] }
            if action == "getCompanionCapabilities" { return ["actions": [["action": "submitSecretRequest"]]] }
            if action == "submitSecretRequest" { sent.append(payload); if let failure { throw failure }; pending = [:] }
            return [:]
        })
        let id = try XCTUnwrap(model.activeConnectionID)
        model.connections = [.init(id: id, name: "Fixture", address: "https://uam.invalid")]
        await model.refresh(force: true)
        model.activeChatID = "a"
        let context = model.draftContextID
        func submit(_ value: String, request: String = "uam-control:secret") async -> Bool
        { await model.submitSecret(value, chatID: "a", contextID: context, requestID: request) }

        XCTAssertTrue(model.canEnterSecrets)
        for invalid in ["", "two\nlines", "nul\0", "two\r\nlines", String(repeating: "x", count: 8193)]
        { let ok = await submit(invalid); XCTAssertFalse(ok) }
        let stale = await submit("value", request: "uam-control:other"); XCTAssertFalse(stale)
        model.connections = [.init(id: id, name: "Fixture", address: "http://127.0.0.1:1")]
        XCTAssertFalse(model.canEnterSecrets, "Cleartext never carries a secret")
        let cleartext = await submit("value"); XCTAssertFalse(cleartext)
        model.connections = [.init(id: id, name: "Fixture", address: "https://uam.invalid")]
        model.capabilities = ["actions": [WireObject]()]
        XCTAssertFalse(model.canEnterSecrets, "An older computer takes no secret from the phone")
        model.capabilities = ["actions": [["action": "submitSecretRequest"]]]
        XCTAssertTrue(sent.isEmpty)

        failure = .conflict("The secret request is no longer waiting.")
        let failed = await submit(" typed value "); XCTAssertFalse(failed)
        XCTAssertEqual(model.error, "The secret request is no longer waiting.", "Only the computer's reason is shown")
        failure = nil
        let delivered = await submit(" typed value "); XCTAssertTrue(delivered)
        XCTAssertEqual(sent.last?.text("value"), " typed value ")
        XCTAssertEqual(sent.last.map { Set($0.keys) }, ["chatId", "requestId", "value"])
        let repeated = await submit(" typed value "); XCTAssertFalse(repeated)
        XCTAssertEqual(sent.count, 2, "A settled request takes no second value")
    }

    func testSecretRequestIsDeclinedOrAllowedWithoutAValue() async throws
    {
        var answers: [String] = []
        let model = try model(handler: { action, payload in
            if action == "resolveAcpUserInput" { answers.append(((payload["answers"] as? WireObject)?["secretRequest"] as? [String])?.joined() ?? "") }
            if action == "getInitialState" { return ["chats": [["id": "a", "acpSession": ["pendingUserInput": ["requestId": "uam-control:secret"]]]], "folders": [], "bootId": "test", "settings": [:], "providers": []] }
            return [:]
        })
        await model.refresh(force: true)
        model.activeChatID = "a"
        for allow in [false, true]
        {
            let ok = await model.answerSecretRequest(allow: allow, chatID: "a", contextID: model.draftContextID, requestID: "uam-control:secret")
            XCTAssertTrue(ok)
        }
        let stale = await model.answerSecretRequest(allow: false, chatID: "a", contextID: model.draftContextID, requestID: "uam-control:other")
        XCTAssertFalse(stale)
        XCTAssertEqual(answers, ["Deny", "Allow"])
    }

    func testOtherHeldChangesShowNoticeWithoutHolding() async throws
    {
        let model = try model(handler: { action, _ in
            if action == "setChatUamAgent" || action == "resolveAcpUserInput" { throw CompanionError.http(status: 428) }
            return [:]
        })
        model.connected = true
        _ = await model.perform("setChatUamAgent", ["chatId": "a", "agentId": "x"])
        XCTAssertEqual(model.error, CompanionError.http(status: 428).localizedDescription)
        model.error = nil
        _ = await model.perform("resolveAcpUserInput", ["chatId": "a", "requestId": "provider-1"])
        XCTAssertNotNil(model.error)
        XCTAssertTrue(model.awaitingDesktopConfirmation.isEmpty, "Only UAM Control answers are held per request")
    }

    private func sendModel(_ reply: @escaping () throws -> WireObject) throws -> MobileAppModel
    {
        try model(handler: { action, _ in
            if action == "sendAcpPrompt" { return try reply() }
            if action == "getInitialState" { return ["chats": [["id": "a", "providerId": "codex-cli"]], "folders": [], "bootId": "test", "settings": [:], "providers": []] }
            if action == "getChatMessages" { return ["chatId": "a", "startIndex": 0, "totalCount": 0, "messages": []] }
            return [:]
        })
    }

    func testDuplicateSendReplySettlesTheDraftLikeAnAcknowledgement() async throws
    {
        let model = try sendModel { ["duplicateSend": true, "originRequestId": "earlier"] }
        model.connected = true
        await model.refresh(force: true); model.activeChatID = "a"
        _ = await model.openChat("a")
        model.draft = ComposerDraft(text: "once")
        await model.sendDraft()
        XCTAssertEqual(model.draft.text, "", "The computer already admitted this message")
        XCTAssertNil(model.error)
    }

    func testSendStillInProgressKeepsTheDraftAndShowsTheComputersMessage() async throws
    {
        let message = "This message is still being sent; check the chat before sending it again."
        let model = try sendModel { throw CompanionError.conflict(message) }
        model.connected = true
        await model.refresh(force: true); model.activeChatID = "a"
        _ = await model.openChat("a")
        model.draft = ComposerDraft(text: "once")
        await model.sendDraft()
        XCTAssertEqual(model.draft.text, "once")
        XCTAssertEqual(model.error, message)
    }

    func testHeldSettingsFormWaitsThenSavesOrRestoresItsDifference() async throws
    {
        var saves = 0
        let model = try model(handler: { action, _ in
            if action == "setProviderChatDefaults" { saves += 1; throw CompanionError.http(status: 428) }
            return [:]
        })
        model.connected = true
        model.capabilities = ["actions": ["setProviderChatDefaults"]]
        let before = ["commandSafetyTier": "off"], submitted = ["commandSafetyTier": "yolo"]
        func heldDraft() async -> ComputerSettingsDraft
        {
            let draft = ComputerSettingsDraft()
            draft.load(before, connectionID: model.activeConnectionID)
            draft.values = submitted
            await draft.save(model: model, action: "setProviderChatDefaults", payload: [:])
            return draft
        }
        let confirmed = await heldDraft()
        XCTAssertTrue(confirmed.awaitingConfirmation)
        XCTAssertNil(confirmed.error)
        XCTAssertFalse(confirmed.changed, "Save stays off while the computer holds the change")
        await confirmed.save(model: model, action: "setProviderChatDefaults", payload: [:])
        XCTAssertEqual(saves, 1)
        confirmed.reconcile(before)
        XCTAssertTrue(confirmed.awaitingConfirmation, "Unchanged settings keep waiting before the deadline")
        confirmed.reconcile(submitted)
        XCTAssertFalse(confirmed.awaitingConfirmation)
        XCTAssertTrue(confirmed.saved, "Settings matching the submission show as saved")

        let expired = await heldDraft()
        expired.reconcile(before, now: .now.addingTimeInterval(MobileAppModel.desktopConfirmationSeconds + 1))
        XCTAssertFalse(expired.awaitingConfirmation)
        XCTAssertEqual(expired.original, before)
        XCTAssertTrue(expired.changed, "After the deadline the unsaved difference and Save come back")
    }

    func testRunningTurnSendFollowsTheDesktopPreferenceAndOffersTheOtherAction() async throws
    {
        var chat: WireObject = ["id": "a", "providerId": "codex-cli", "acpSession": ["processing": true]]
        var settings: WireObject = [:]
        var providers: [WireObject] = [["id": "codex-cli", "supportsNativeSteering": true], ["id": "gemini-cli"]]
        var steers: [Bool] = []
        let model = try model(handler: { action, payload in
            if action == "sendAcpPrompt" { steers.append(payload["steerNow"] as? Bool ?? false) }
            if action == "getInitialState" { return ["chats": [chat], "folders": [], "bootId": "test", "settings": settings, "providers": providers] }
            if action == "getChatMessages" { return ["chatId": "a", "startIndex": 0, "totalCount": 0, "messages": []] }
            return [:]
        })
        model.connected = true
        func load() async { await model.refresh(force: true); model.activeChatID = "a" }
        func send(alternate: Bool = false) async { model.draft = ComposerDraft(text: "next"); await model.sendDraft(alternate: alternate) }
        await load()
        _ = await model.openChat("a")

        // Queue for next turn is the default; the other action steers.
        XCTAssertEqual(model.activeTurnSend(for: try XCTUnwrap(model.chat)), ActiveTurnSend(steer: false, interrupts: false))
        await send(); await send(alternate: true)
        XCTAssertEqual(steers, [false, true])

        // Steer active turn makes Send steer, and the other action queues.
        settings = ["steerActiveTurnOnSend": true]; await load()
        XCTAssertEqual(model.activeTurnSend(for: try XCTUnwrap(model.chat))?.label, "Steer active turn")
        await send(); await send(alternate: true)
        XCTAssertEqual(steers, [false, true, true, false])

        // A provider without native steering says it interrupts the turn first.
        chat["providerId"] = "gemini-cli"; await load()
        XCTAssertEqual(model.activeTurnSend(for: try XCTUnwrap(model.chat))?.alternateLabel, "Queue for next turn instead")
        XCTAssertEqual(model.activeTurnSend(for: try XCTUnwrap(model.chat))?.label, "Interrupt and steer")

        // A turn waiting for a compute pool slot, or no running turn, sends ordinary input.
        chat["acpSession"] = ["processing": true, "computePoolWait": ["poolName": "pool", "inUse": 1, "limit": 1]]; await load()
        XCTAssertNil(model.activeTurnSend(for: try XCTUnwrap(model.chat)))
        await send()
        chat["acpSession"] = ["processing": false]; providers = []; await load()
        XCTAssertNil(model.activeTurnSend(for: try XCTUnwrap(model.chat)))
        await send(alternate: true)
        XCTAssertEqual(steers, [false, true, true, false, false, false])
    }

    func testNativeModelOptionsSendOnlyExactContractAndPreserveComposerDraft() async throws
    {
        let chat = nativeRoutingChat()
        var requests: [(String, WireObject)] = []
        let model = try model(handler: { action, payload in
            requests.append((action, payload))
            if action == "getInitialState" { return ["chats": [chat], "folders": [], "bootId": "test"] }
            if action == "getCompanionCapabilities" { return ["actions": ["setNativeModelOption", "refreshNativeModelOptions"]] }
            if action == "getChatMessages" { return ["chatId": "a", "startIndex": 0, "totalCount": 0, "messages": []] }
            return ["pending": true]
        })
        model.chats = [MobileChat(raw: chat)]; model.activeChatID = "a"; model.connected = true
        model.capabilities = ["actions": ["setNativeModelOption", "refreshNativeModelOptions"]]
        model.draft = ComposerDraft(text: "Keep my independent draft")
        let context = model.draftContextID, owner = try XCTUnwrap(model.chat?.nativeAutoRouting?.ownership)
        let chosen = await model.requestNativeAutoRouting(.value(" Vendor/Fast:V2 "), ownership: owner, contextID: context)
        XCTAssertTrue(chosen)
        let defaults = await model.requestNativeAutoRouting(.value(nil), ownership: owner, contextID: context)
        XCTAssertTrue(defaults)
        let refreshed = await model.requestNativeAutoRouting(.absent, ownership: owner, contextID: context)
        XCTAssertTrue(refreshed)
        let controls = requests.filter { ["setNativeModelOption", "refreshNativeModelOptions"].contains($0.0) }
        XCTAssertEqual(controls.count, 3)
        XCTAssertEqual(controls[0].1.text("value"), " Vendor/Fast:V2 ")
        XCTAssertEqual(Set(controls[0].1.keys), Set(["chatId", "nativeSessionId", "executionHostId", "lifetime", "optionId", "value"]))
        XCTAssertTrue(controls[1].1["value"] is NSNull)
        XCTAssertEqual(Set(controls[2].1.keys), Set(["chatId", "nativeSessionId", "executionHostId", "lifetime"]))
        XCTAssertEqual(model.chat?.nativeAutoRouting?.effective, .absent, "Transport acceptance cannot invent an effective preference")
        XCTAssertEqual(model.draft.text, "Keep my independent draft")
        XCTAssertFalse(requests.contains { $0.0 == "sendAcpPrompt" })
    }

    func testNativeModelOptionLateReplyCannotSettleAnotherPhoneContext() async throws
    {
        let gate = Gate(), model = try model(gate)
        gate.heldActions = ["setNativeModelOption"]
        model.chats = [MobileChat(raw: nativeRoutingChat()), MobileChat(raw: ["id": "b"])]; model.activeChatID = "a"; model.connected = true
        model.capabilities = ["actions": ["setNativeModelOption"]]
        let context = model.draftContextID, owner = try XCTUnwrap(model.chat?.nativeAutoRouting?.ownership)
        let pending = Task { await model.requestNativeAutoRouting(.value(nil), ownership: owner, contextID: context) }
        await waitForCalls(1, gate)
        model.closeChat(); model.activeChatID = "b"; model.draft = ComposerDraft(text: "Other chat draft")
        gate.release(0, ["pending": true])
        let settled = await pending.value
        XCTAssertFalse(settled)
        XCTAssertEqual(model.activeChatID, "b"); XCTAssertEqual(model.draft.text, "Other chat draft")
        XCTAssertEqual(gate.seenActions, ["setNativeModelOption"], "Navigation cannot refresh or replay a stale mutation")
        XCTAssertNil(model.error)
    }

    func testModelSettingsUseExactValuesAndRefuseStaleProviderOrContext() async throws
    {
        let gate = Gate(), model = try model(gate)
        gate.heldActions = ["setChatModel"]
        model.activeChatID = "a"; model.connected = true
        model.chats = [MobileChat(raw: ["id": "a", "providerId": "codex-cli", "modelId": "Existing/Model"])]
        model.capabilities = ["actions": ["setChatModel", "setChatCodexOptions"]]
        let context = model.draftContextID
        let stale = await model.performChatModelSetting("setChatCodexOptions", chatID: "a", contextID: context,
            values: ["reasoningEffort": "deep/custom"], expectedProviderID: "claude-cli", expectedModelID: "Existing/Model")
        XCTAssertFalse(stale); XCTAssertTrue(gate.seenActions.isEmpty)
        let pending = Task { await model.performChatModelSetting("setChatModel", chatID: "a", contextID: context,
            values: ["modelId": "Vendor/ExactCase:V2"], expectedProviderID: "codex-cli", expectedModelID: "Existing/Model") }
        await waitForCalls(1, gate)
        XCTAssertEqual(gate.calls[0].payload.text("modelId"), "Vendor/ExactCase:V2")
        XCTAssertEqual(Set(gate.calls[0].payload.keys), Set(["chatId", "modelId"]), "Local stale checks do not invent companion fields")
        model.closeChat(); model.activeChatID = "b"; model.draft = ComposerDraft(text: "Parent-independent draft")
        gate.release(0)
        let result = await pending.value
        XCTAssertFalse(result); XCTAssertEqual(model.draft.text, "Parent-independent draft")
        XCTAssertEqual(gate.seenActions, ["setChatModel"])
    }

    func testModelSettingsRejectChangedHostWorkspaceFolderAndRootIncarnation() async throws
    {
        let original: WireObject = ["id": "a", "providerId": "codex-cli", "modelId": "Vendor/ExactCase:V2",
            "executionHostId": "synthetic-host-a", "workspaceDirectory": "synthetic-workspace-a", "folderId": "synthetic-project-a",
            "createdAt": "2026-10-23T12:00:00Z"]
        let origin = MobileChat(raw: original)
        let replacements = [("executionHostId", "synthetic-host-b"), ("workspaceDirectory", "synthetic-workspace-b"),
                            ("folderId", "synthetic-project-b"), ("createdAt", "2026-10-24T12:00:00Z"), ("", "")]
        for (field, value) in replacements
        {
            let gate = Gate()
            gate.heldActions = []
            var sent: [WireObject] = []
            var current = original
            if !field.isEmpty { current[field] = value }
            let model = try model(gate, handler: { action, payload in
                if action == "setChatCodexOptions" { sent.append(payload) }
                if action == "getInitialState" { return ["chats": [current], "folders": [], "providers": [], "bootId": "synthetic-context"] }
                return await gate.request(action, payload)
            })
            model.activeChatID = "a"; model.connected = true
            model.chats = [MobileChat(raw: current)]
            model.capabilities = ["actions": ["setChatCodexOptions"]]
            model.draft = ComposerDraft(text: "Independent parent draft")
            let result = await model.performChatModelSetting("setChatCodexOptions", chatID: origin.id, contextID: model.draftContextID,
                values: ["reasoningEffort": "Vendor/Deep:V2"], expectedProviderID: origin.providerID,
                expectedModelID: origin.modelID, expectedContext: origin.modelSettingsContext)
            if field.isEmpty
            {
                XCTAssertTrue(result)
                XCTAssertEqual(sent.count, 1)
                XCTAssertEqual(sent.first?.text("reasoningEffort"), "Vendor/Deep:V2")
                XCTAssertEqual(Set(sent.first?.keys.map { $0 } ?? []), Set(["chatId", "reasoningEffort"]), "Local ownership never expands companion payloads")
            }
            else
            {
                XCTAssertFalse(result, "A changed \(field) must retire the original setting intent")
                XCTAssertTrue(sent.isEmpty, "A changed \(field) must not reach the companion")
            }
            XCTAssertEqual(model.draft.text, "Independent parent draft")
        }
    }

    func testModelSettingLateReplyCannotSettleChangedExecutionContext() async throws
    {
        let gate = Gate(), model = try model(gate)
        gate.heldActions = ["setChatCodexOptions"]
        var raw: WireObject = ["id": "a", "providerId": "codex-cli", "modelId": "Vendor/ExactCase:V2",
            "executionHostId": "synthetic-host-a", "workspaceDirectory": "synthetic-workspace-a", "folderId": "synthetic-project-a",
            "createdAt": "2026-10-23T12:00:00Z"]
        let origin = MobileChat(raw: raw)
        model.chats = [origin]; model.activeChatID = "a"; model.connected = true
        model.capabilities = ["actions": ["setChatCodexOptions"]]
        let context = model.draftContextID
        let pending = Task { await model.performChatModelSetting("setChatCodexOptions", chatID: origin.id, contextID: context,
            values: ["reasoningEffort": "Vendor/Deep:V2"], expectedProviderID: origin.providerID,
            expectedModelID: origin.modelID, expectedContext: origin.modelSettingsContext) }
        await waitForCalls(1, gate)
        raw["executionHostId"] = "synthetic-host-b"; model.chats = [MobileChat(raw: raw)]
        model.draft = ComposerDraft(text: "Newer context draft")
        gate.release(0)
        let acceptedHere = await pending.value
        XCTAssertFalse(acceptedHere)
        XCTAssertEqual(model.draftContextID, context, "The execution context changed without phone navigation")
        XCTAssertEqual(model.chat?.hostID, "synthetic-host-b")
        XCTAssertEqual(model.draft.text, "Newer context draft")
        XCTAssertEqual(gate.seenActions, ["setChatCodexOptions"], "A late old-context reply cannot refresh or settle the replacement context")
        XCTAssertNil(model.error)
    }

    @MainActor private final class RefreshFixture
    {
        var stateFailure: CompanionError?
        var capabilitiesFailure: CompanionError?
        var stateUnchanged = false
        var resourceCollections: [WireObject]?
        var capabilitiesCalls = 0
        func request(_ action: String, _ payload: WireObject) async throws -> WireObject
        {
            if action == "getCompanionCapabilities"
            {
                capabilitiesCalls += 1
                if let capabilitiesFailure { throw capabilitiesFailure }
                return ["actions": [["action": "renameSession", "chatScoped": true, "readOnly": false]]]
            }
            if let stateFailure { throw stateFailure }
            if stateUnchanged { return ["unchanged": true] }
            var state: WireObject = ["chats": [["id": "a", "title": "Confirmed snapshot"]], "folders": [], "bootId": "fixture", "stateRevision": 1]
            if let resourceCollections { state["resourceCollections"] = resourceCollections }
            return state
        }
    }

    func testRefreshFailureRecoveryDoesNotUseMutationErrorStorage() async throws
    {
        let fixture = RefreshFixture(), model = try model(handler: fixture.request)
        fixture.stateFailure = .network(code: -1004)
        await model.refresh(force: true)
        XCTAssertFalse(model.connected)
        XCTAssertNil(model.lastUpdated)
        XCTAssertNil(model.error, "A connection read failure must not become a chat mutation warning")
        let unreachable = try XCTUnwrap(model.connectionProblem)
        XCTAssertTrue(unreachable.contains("could not be reached"))
        XCTAssertFalse(unreachable.contains("Check the chat"))
        fixture.stateFailure = nil
        await model.refresh(force: true)
        XCTAssertTrue(model.connected)
        XCTAssertNil(model.connectionProblem)
        XCTAssertEqual(model.chats.first?.title, "Confirmed snapshot")
        let updated = model.lastUpdated
        XCTAssertNotNil(updated)
        fixture.stateFailure = .network(code: -1001)
        await model.refresh(force: true)
        XCTAssertFalse(model.connected)
        XCTAssertEqual(model.lastUpdated, updated, "A failed read must retain the last successful snapshot time")
        XCTAssertEqual(model.chats.first?.title, "Confirmed snapshot")
        XCTAssertNil(model.error)
        XCTAssertTrue(model.connectionProblem?.contains("did not respond in time") == true)
        fixture.stateFailure = nil
        fixture.stateUnchanged = true
        await model.refresh()
        XCTAssertTrue(model.connected)
        XCTAssertNil(model.connectionProblem, "An unchanged snapshot is also a successful reconnect")
    }

    func testSnapshotPreservesCollectionHierarchyAndResetsConnectionOwnership() async throws
    {
        let fixture = RefreshFixture(), model = try model(handler: fixture.request)
        let collections: [WireObject] = [
            ["id": "work", "name": "Work", "collapsed": true,
             "references": [["id": "ref-b", "type": "workspace-folder", "target": "folder-b", "label": "Second"],
                            ["id": "ref-a", "type": "workspace-folder", "target": "folder-a", "label": "First"]],
             "customIcon": ["kind": "emoji", "value": "📁"], "futureMetadata": ["preserve": true]],
            ["id": "personal", "name": "Personal", "collapsed": false, "references": []]
        ]
        fixture.resourceCollections = collections
        await model.refresh(force: true)
        let retained = try JSONSerialization.data(withJSONObject: model.resourceCollections, options: .sortedKeys)
        XCTAssertEqual(retained, try JSONSerialization.data(withJSONObject: collections, options: .sortedKeys))
        fixture.resourceCollections = []
        fixture.stateUnchanged = true
        await model.refresh()
        XCTAssertEqual(model.resourceCollections.map { $0.text("id") }, ["work", "personal"])
        fixture.stateUnchanged = false
        await model.refresh(force: true)
        XCTAssertTrue(model.resourceCollections.isEmpty, "An authoritative empty collection list removes old hierarchy")

        fixture.resourceCollections = collections
        await model.refresh(force: true)
        let nextID = "isolated-" + UUID().uuidString
        model.connections = [.init(id: nextID, name: "Other fixture", address: "https://other.invalid")]
        model.switchConnection(nextID)
        XCTAssertTrue(model.resourceCollections.isEmpty, "Collections belong to the original main computer")
        fixture.resourceCollections = nil // Older hosts omit this optional field.
        await model.refresh(force: true)
        XCTAssertTrue(model.resourceCollections.isEmpty)
    }

    func testSnapshotReadsPreserveUnrelatedMutationAndDraftErrors() async throws
    {
        let fixture = RefreshFixture(), model = try model(handler: fixture.request)
        for original in ["Uncertain send: Check the chat before trying again.", "Your saved draft could not be read on this phone."]
        {
            model.error = original
            fixture.stateFailure = .network(code: -1004)
            await model.refresh(force: true)
            XCTAssertEqual(model.error, original)
            XCTAssertNotNil(model.connectionProblem)
            fixture.stateFailure = nil
            await model.refresh(force: true)
            XCTAssertTrue(model.connected)
            XCTAssertEqual(model.error, original)
            XCTAssertNil(model.connectionProblem)
            fixture.stateUnchanged = true
            await model.refresh()
            XCTAssertEqual(model.error, original)
            fixture.stateUnchanged = false
        }
    }

    func testOptionalCapabilitiesFailureDoesNotInvalidateAcceptedSnapshotAndCanRetry() async throws
    {
        let fixture = RefreshFixture(), model = try model(handler: fixture.request)
        fixture.capabilitiesFailure = .network(code: -1004)
        await model.refresh(force: true)
        XCTAssertTrue(model.connected)
        XCTAssertEqual(model.chats.first?.title, "Confirmed snapshot")
        XCTAssertNil(model.error)
        XCTAssertEqual(fixture.capabilitiesCalls, 1)
        XCTAssertNil(model.connectionProblem)
        fixture.capabilitiesFailure = nil
        fixture.stateUnchanged = true
        await model.refresh()
        XCTAssertTrue(model.connected)
        XCTAssertEqual(fixture.capabilitiesCalls, 2)
        XCTAssertTrue(model.supports("renameSession"))
        XCTAssertNil(model.connectionProblem)
    }

    func testUnsupportedCapabilitiesDiscoveryIsNotRepeatedAfterSuccessfulSnapshots() async throws
    {
        let fixture = RefreshFixture(), model = try model(handler: fixture.request)
        fixture.capabilitiesFailure = .http(status: 403)
        await model.refresh(force: true)
        fixture.stateUnchanged = true
        await model.refresh()
        XCTAssertTrue(model.connected)
        XCTAssertEqual(fixture.capabilitiesCalls, 1)
        XCTAssertNil(model.error)
    }

    func testConnectionReadMessagesAreContextualAndNeverEchoResponseSecrets() async throws
    {
        let fixture = RefreshFixture(), model = try model(handler: fixture.request)
        let cases: [(CompanionError, String, Bool)] = [
            (.network(code: -1009), "iPhone is offline", false),
            (.network(code: -1004), "could not be reached", false),
            (.network(code: -1001), "did not respond in time", false),
            (.http(status: 401), "saved access token", true),
            (.invalidToken, "saved access token", true),
            (.invalidPairingCertificate, "Scan a fresh pairing code", true),
            (.invalidEndpoint, "HTTPS address", true),
            (.insecureEndpoint, "HTTPS address", true),
            (.redirectForbidden, "HTTPS address", true),
            (.http(status: 404), "HTTPS address", true),
            (.http(status: 503), "could not be loaded", false),
            (.invalidResponse("response-secret-do-not-echo"), "could not be loaded", false)
        ] + (-1206 ... -1200).map { (.network(code: $0), "Scan a fresh pairing code", true) }
        for (failure, expected, requiresPairing) in cases
        {
            fixture.stateFailure = failure
            await model.refresh(force: true)
            let message = try XCTUnwrap(model.connectionProblem)
            XCTAssertTrue(message.contains(expected))
            XCTAssertEqual(model.connectionRequiresPairing, requiresPairing)
            XCTAssertFalse(message.contains("response-secret-do-not-echo"))
            XCTAssertFalse(message.contains("Check the chat"))
            XCTAssertNil(model.error)
            fixture.stateFailure = nil
            fixture.stateUnchanged = true
            await model.refresh()
            XCTAssertFalse(model.connectionRequiresPairing, "A successful unchanged snapshot clears pairing recovery")
            XCTAssertNil(model.connectionProblem)
            fixture.stateUnchanged = false
        }
        // A new transient failure replaces recovery guidance rather than keeping
        // an old Pair again action latched across different failure types.
        for failure in [CompanionError.http(status: 401), .network(code: -1004)]
        {
            fixture.stateFailure = failure
            await model.refresh(force: true)
            XCTAssertEqual(model.connectionRequiresPairing, failure == .http(status: 401))
        }
        fixture.stateFailure = .invalidToken
        await model.refresh(force: true)
        XCTAssertTrue(model.connectionRequiresPairing)
        let otherID = "isolated-" + UUID().uuidString
        model.connections = [.init(id: otherID, name: "Other fixture", address: "https://other.invalid")]
        model.switchConnection(otherID)
        XCTAssertNil(model.connectionProblem, "Connection feedback belongs to the previous origin")
        XCTAssertFalse(model.connectionRequiresPairing)
    }

    func testOptionalDiscoveryCannotRequirePairingAfterAnAuthenticatedSnapshot() async throws
    {
        let failures: [CompanionError] = [
            .http(status: 401), .http(status: 404), .invalidPairingCertificate,
            .network(code: -1202), .network(code: -1004)
        ]
        for failure in failures
        {
            let fixture = RefreshFixture(), model = try model(handler: fixture.request)
            fixture.capabilitiesFailure = failure
            model.error = "Preserve the uncertain send and its draft."
            await model.refresh(force: true)
            XCTAssertTrue(model.connected)
            XCTAssertNil(model.connectionProblem)
            XCTAssertFalse(model.connectionRequiresPairing)
            XCTAssertEqual(model.error, "Preserve the uncertain send and its draft.")
        }
    }

    func testRestoredConnectionWithoutCredentialExplainsPairingRecovery() throws
    {
        let suite = "uam-missing-credential-" + UUID().uuidString
        let preferences = try XCTUnwrap(UserDefaults(suiteName: suite))
        addTeardownBlock { UserDefaults(suiteName: suite)?.removePersistentDomain(forName: suite) }
        let connection = MobileConnection(id: UUID().uuidString, name: "Restored computer", address: "https://example.invalid")
        preferences.set(try JSONEncoder().encode([connection]), forKey: "uam.connections")
        preferences.set(connection.id, forKey: "uam.activeConnection")
        let model = MobileAppModel(preferences: preferences)
        model.setForeground(false)
        XCTAssertEqual(model.connection?.id, connection.id)
        XCTAssertFalse(model.connected)
        XCTAssertTrue(model.connectionRequiresPairing)
        XCTAssertTrue(model.connectionProblem?.contains("pair it again") == true)
        XCTAssertNil(model.error)
    }

    func testSavedConnectionSetupFailuresKeepRepairAvailableWithoutAClient() async throws
    {
        let cases: [(String, String?, String?)] = [
            ("https://saved.invalid", nil, nil),
            ("https://[", "fixture", nil),
            ("http://saved.invalid", "fixture", nil),
            ("https://saved.invalid", "fixture", "invalid-public-certificate"),
            ("https://saved.invalid", "token with spaces", nil)
        ]
        for (address, token, certificate) in cases
        {
            let suite = "uam-setup-recovery-" + UUID().uuidString
            let preferences = try XCTUnwrap(UserDefaults(suiteName: suite))
            addTeardownBlock { UserDefaults(suiteName: suite)?.removePersistentDomain(forName: suite) }
            let saved = MobileConnection(id: "saved", name: "Saved fixture", address: address, pairingCertificate: certificate)
            preferences.set(try JSONEncoder().encode([saved]), forKey: "uam.connections")
            preferences.set(saved.id, forKey: "uam.activeConnection")
            var availableToken = token
            let model = MobileAppModel(preferences: preferences, credentialReader: { _ in availableToken })
            model.setForeground(false)
            let problem = try XCTUnwrap(model.connectionProblem)
            XCTAssertTrue(model.connectionRequiresPairing)
            XCTAssertFalse(model.connected)
            XCTAssertNil(model.error)
            model.error = "Keep the unrelated draft error"
            await model.refresh(force: true) // There is no client to poll.
            XCTAssertEqual(model.connectionProblem, problem)
            XCTAssertTrue(model.connectionRequiresPairing)
            XCTAssertEqual(model.error, "Keep the unrelated draft error")
            model.error = nil
            XCTAssertEqual(model.connectionProblem, problem)
            XCTAssertTrue(model.connectionRequiresPairing)

            // Reconfiguration succeeds without a network call, and clears only
            // setup feedback; the new client can later perform its own refresh.
            model.connections = [.init(id: "valid", name: "Valid fixture", address: "https://valid.invalid")]
            availableToken = "fixture"
            model.switchConnection("valid")
            XCTAssertNil(model.connectionProblem)
            XCTAssertFalse(model.connectionRequiresPairing)
        }
    }

    func testRemovingLastConnectionClearsEveryConnectionProjection() throws
    {
        let model = try model()
        let id = try XCTUnwrap(model.activeConnectionID)
        model.connections = [.init(id: id, name: "Fixture", address: "https://example.invalid")]
        model.chats = [.init(raw: ["id": "a"])]; model.activeChatID = "a"
        model.providers = [["id": "private-provider"]]; model.folders = [["id": "folder"]]
        model.resourceCollections = [["id": "private-collection", "references": [["target": "folder"]]]]
        model.catalogs = [["id": "catalog"]]; model.settings = ["workspace": "private"]
        model.capabilities = ["actions": ["renameSession"]]; model.appVersion = "old"
        model.lastUpdated = .now; model.turnElapsedMilliseconds = 1500; model.runtimeMetricsReceivedAt = .now
        model.historyStartIndex = 30; model.historyTotal = 60; model.loadingHistory = true; model.loadingOlder = true
        model.busyActions = ["send"]; model.draft = .init(text: "retained on disk")
        model.removeConnection(id)
        XCTAssertNil(model.activeConnectionID); XCTAssertNil(model.activeChatID)
        XCTAssertTrue(model.chats.isEmpty && model.providers.isEmpty && model.folders.isEmpty && model.catalogs.isEmpty)
        XCTAssertTrue(model.resourceCollections.isEmpty)
        XCTAssertTrue(model.settings.isEmpty && model.capabilities.isEmpty && model.messages.isEmpty)
        XCTAssertEqual(model.appVersion, ""); XCTAssertNil(model.lastUpdated)
        XCTAssertNil(model.turnElapsedMilliseconds); XCTAssertNil(model.runtimeMetricsReceivedAt)
        XCTAssertEqual(model.historyStartIndex, 0); XCTAssertEqual(model.historyTotal, 0)
        XCTAssertFalse(model.loadingHistory || model.loadingOlder || model.refreshing || model.connected)
        XCTAssertTrue(model.busyActions.isEmpty); XCTAssertEqual(model.draft.text, "")
    }

    func testNavigationLoadsNewChatWithoutWaitingForOldHistoryAndRejectsReturnRace() async throws
    {
        let gate = Gate(), model = try model(gate)
        let first = Task { await model.openChat("a") }
        await waitForCalls(1, gate)
        let second = Task { await model.openChat("b") }
        await waitForCalls(2, gate)
        let reopened = Task { await model.openChat("a") }
        await waitForCalls(3, gate)
        gate.release(2, page("a", "current a"))
        let reopenedResult = await reopened.value
        XCTAssertTrue(reopenedResult)
        gate.release(1, page("b", "stale b")); gate.release(0, page("a", "stale a"))
        let firstResult = await first.value, secondResult = await second.value
        XCTAssertFalse(firstResult); XCTAssertFalse(secondResult)
        XCTAssertEqual(model.activeChatID, "a")
        XCTAssertEqual(model.messages.map(\.content), ["current a"])
        XCTAssertFalse(model.loadingHistory)
    }

    func testOldActionCannotClearNewConnectionsBusyFlag() async throws
    {
        let gate = Gate(), model = try model(gate)
        let old = Task { await model.perform("renameSession", ["chatId": "a"]) }
        await waitForCalls(1, gate)
        let nextID = "isolated-" + UUID().uuidString
        model.connections.append(.init(id: nextID, name: "Next", address: "https://next.invalid"))
        model.lastUpdated = .now; model.turnElapsedMilliseconds = 1000
        model.switchConnection(nextID)
        XCTAssertNil(model.lastUpdated); XCTAssertNil(model.turnElapsedMilliseconds)
        let current = Task { await model.perform("renameSession", ["chatId": "b"]) }
        await waitForCalls(2, gate)
        gate.release(0)
        let oldResult = await old.value
        XCTAssertFalse(oldResult)
        XCTAssertTrue(model.busyActions.contains("renameSession"))
        gate.release(1)
        let currentResult = await current.value
        XCTAssertTrue(currentResult)
        XCTAssertFalse(model.busyActions.contains("renameSession"))
    }

    func testDismissedCreationNeverOpensOrPromptsCreatedChat() async throws
    {
        let gate = Gate(), model = try model(gate)
        let create = Task { await model.createChat(folder: ["id": "folder"], provider: "codex-cli", model: "", text: "retain this", attachments: []) }
        await waitForCalls(1, gate)
        model.cancelPendingChatCreation()
        gate.release(0, ["chatId": "created"])
        let createResult = await create.value
        XCTAssertFalse(createResult)
        XCTAssertNil(model.activeChatID)
        XCTAssertEqual(gate.calls.map(\.action), ["createSession"])
    }

    func testDelayedCreationCannotStealNavigationOrOverwriteAnotherDraft() async throws
    {
        let gate = Gate(), model = try model(gate)
        let create = Task { await model.createChat(folder: ["id": "folder"], provider: "codex-cli", model: "", text: "new chat text", attachments: []) }
        await waitForCalls(1, gate)
        let open = Task { await model.openChat("b") }
        await waitForCalls(2, gate)
        gate.release(1, page("b", "current b"))
        let opened = await open.value
        XCTAssertTrue(opened)
        model.draft.text = "keep b draft"
        gate.release(0, ["chatId": "created"])
        let created = await create.value
        XCTAssertFalse(created)
        XCTAssertEqual(model.activeChatID, "b")
        XCTAssertEqual(model.draft.text, "keep b draft")
        XCTAssertFalse(gate.seenActions.contains("sendAcpPrompt"))
    }

    func testSwitchWhileBackgroundedDoesNotStartPolling() async throws
    {
        let gate = Gate(), model = try model(gate)
        let nextID = "isolated-" + UUID().uuidString
        model.connections.append(.init(id: nextID, name: "Next", address: "https://next.invalid"))
        model.switchConnection(nextID)
        for _ in 0..<20 { await Task.yield() }
        XCTAssertTrue(gate.seenActions.isEmpty)
    }

    private func isolatedDraftStore() throws -> DraftStore
    {
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString, isDirectory: true)
        addTeardownBlock { try? FileManager.default.removeItem(at: directory) }
        return DraftStore(directory: directory)
    }

    private func corruptManifest(_ store: DraftStore, _ context: DraftContext) throws -> URL
    {
        try store.save(.init(text: "Preserve the unreadable original"), in: context)
        let encoder = JSONEncoder(); encoder.outputFormatting = [.sortedKeys]
        let hash = SHA256.hash(data: try encoder.encode(context)).map { String(format: "%02x", $0) }.joined()
        let url = store.directory.appendingPathComponent(hash + ".json")
        try Data("{unreadable fixture".utf8).write(to: url)
        return url
    }

    func testUnreadableChatDraftBlocksWritesAndSendUntilSuccessfulReopen() async throws
    {
        let store = try isolatedDraftStore(), gate = Gate()
        gate.heldActions = []
        let model = try model(gate, directory: store.directory)
        let connection = try XCTUnwrap(model.activeConnectionID)
        let damaged = DraftContext.chat(connectionID: connection, chatID: "a")
        let other = DraftContext.chat(connectionID: connection, chatID: "b")
        let manifest = try corruptManifest(store, damaged)
        let original = try Data(contentsOf: manifest)
        _ = await model.openChat("a")
        XCTAssertTrue(model.draftUnavailable)
        XCTAssertTrue(model.error?.contains("could not be read") == true)
        model.draft.text = "Must not replace the original"
        model.saveDraftImmediately()
        model.addAttachment(.init(name: "blocked", mimeType: "text/plain", data: Data([1])))
        XCTAssertTrue(model.draft.attachments.isEmpty)
        await model.sendDraft()
        XCTAssertEqual(try Data(contentsOf: manifest), original)
        XCTAssertFalse(gate.seenActions.contains("sendAcpPrompt"))
        XCTAssertFalse(gate.seenActions.contains("stageChatAttachments"))
        _ = await model.openChat("b")
        XCTAssertFalse(model.draftUnavailable)
        model.draft.text = "Other context still saves"
        model.saveDraftImmediately()
        XCTAssertEqual(try store.load(other).text, "Other context still saves")
        XCTAssertTrue(model.isDraftUnavailable(damaged))
        XCTAssertEqual(try Data(contentsOf: manifest), original)
        try store.save(.init(text: "Recovered original"), in: damaged)
        _ = await model.openChat("a")
        XCTAssertFalse(model.draftUnavailable)
        XCTAssertEqual(model.draft.text, "Recovered original")
        model.draft.text = "Editing works again"
        model.saveDraftImmediately()
        XCTAssertEqual(try store.load(damaged).text, "Editing works again")
    }

    func testUnreadableNewChatDraftBlocksAutosaveSettlementAndCreateOnlyInItsContext() async throws
    {
        let store = try isolatedDraftStore(), gate = Gate()
        let model = try model(gate, directory: store.directory)
        let damaged = try XCTUnwrap(model.newDraftContext(projectID: "damaged"))
        let other = try XCTUnwrap(model.newDraftContext(projectID: "other"))
        let manifest = try corruptManifest(store, damaged)
        let original = try Data(contentsOf: manifest)
        let fallback = model.loadNewChatDraft(context: damaged)
        XCTAssertTrue(model.isDraftUnavailable(damaged))
        model.saveNewChatDraft(.init(text: "Must not overwrite"), context: damaged)
        model.clearNewChatDraft(context: damaged, matchingRevision: fallback.revision)
        let created = await model.createChat(folder: ["id": "damaged"], provider: "codex-cli", model: "", text: "Must not send", attachments: [])
        XCTAssertFalse(created)
        XCTAssertTrue(gate.seenActions.isEmpty)
        XCTAssertEqual(try Data(contentsOf: manifest), original)
        _ = model.loadNewChatDraft(context: other)
        model.saveNewChatDraft(.init(text: "Other project"), context: other)
        XCTAssertEqual(try store.load(other).text, "Other project")
        XCTAssertTrue(model.isDraftUnavailable(damaged))
        try store.save(.init(text: "Recovered project"), in: damaged)
        let recovered = model.loadNewChatDraft(context: damaged)
        XCTAssertFalse(model.isDraftUnavailable(damaged))
        XCTAssertEqual(recovered.text, "Recovered project")
        model.saveNewChatDraft(.init(text: "Usable again"), context: damaged)
        XCTAssertEqual(try store.load(damaged).text, "Usable again")
    }

    func testCreatedChatCannotOverwriteUnreadableDestinationDraft() async throws
    {
        let store = try isolatedDraftStore(), gate = Gate()
        gate.heldActions = ["createSession"]
        let model = try model(gate, directory: store.directory)
        let destination = DraftContext.chat(connectionID: try XCTUnwrap(model.activeConnectionID), chatID: "a")
        let manifest = try corruptManifest(store, destination)
        let original = try Data(contentsOf: manifest)
        let pending = Task { await model.createChat(folder: ["id": "project"], provider: "codex-cli", model: "", text: "New prompt", attachments: []) }
        await waitForCalls(1, gate)
        gate.release(0, ["chatId": "a"])
        let created = await pending.value
        XCTAssertFalse(created)
        XCTAssertTrue(model.draftUnavailable)
        XCTAssertEqual(try Data(contentsOf: manifest), original)
        XCTAssertFalse(gate.seenActions.contains("sendAcpPrompt"))
    }

    func testExplicitDiscardRefusesHealthyOrOtherConnectionAndResumesUserSend() async throws
    {
        let store = try isolatedDraftStore(), gate = Gate()
        gate.heldActions = ["sendAcpPrompt"]
        let model = try model(gate, directory: store.directory)
        let damaged = DraftContext.chat(connectionID: try XCTUnwrap(model.activeConnectionID), chatID: "a")
        let healthy = DraftContext.chat(connectionID: damaged.connectionID, chatID: "b")
        let foreign = DraftContext.chat(connectionID: "another-connection", chatID: "a")
        let healthyDraft = ComposerDraft(text: "Keep this healthy draft")
        try store.save(healthyDraft, in: healthy)
        _ = try corruptManifest(store, damaged)
        let foreignManifest = try corruptManifest(store, foreign)
        let foreignBytes = try Data(contentsOf: foreignManifest)
        _ = await model.openChat("a")
        _ = model.loadNewChatDraft(context: foreign)
        XCTAssertTrue(model.draftUnavailable)
        XCTAssertNil(model.discardUnreadableDraft(context: healthy))
        XCTAssertNil(model.discardUnreadableDraft(context: foreign))
        XCTAssertEqual(try store.load(healthy), healthyDraft)
        XCTAssertEqual(try Data(contentsOf: foreignManifest), foreignBytes)
        XCTAssertTrue(model.isDraftUnavailable(foreign))
        let discarded = try XCTUnwrap(model.discardUnreadableDraft(context: damaged))
        XCTAssertEqual(discarded.text, "")
        XCTAssertTrue(discarded.attachments.isEmpty)
        XCTAssertEqual(model.draft, discarded)
        XCTAssertFalse(model.draftUnavailable)
        XCTAssertNil(model.error)
        XCTAssertFalse(gate.seenActions.contains("sendAcpPrompt"))
        model.draft.text = "Send only after explicit user action"
        model.saveDraftImmediately()
        let send = Task { await model.sendDraft() }
        await waitForCalls(1, gate)
        XCTAssertEqual(gate.calls[0].action, "sendAcpPrompt")
        XCTAssertEqual(gate.calls[0].payload.text("chatId"), "a")
        XCTAssertEqual(gate.calls[0].payload.text("text"), "Send only after explicit user action")
        XCTAssertEqual(try store.load(damaged).text, "Send only after explicit user action")
        gate.release(0)
        await send.value
        XCTAssertEqual(model.draft.text, "")
        XCTAssertEqual(try store.load(damaged).text, "")
        XCTAssertEqual(gate.seenActions.filter { $0 == "sendAcpPrompt" }.count, 1)
        XCTAssertEqual(try store.load(healthy), healthyDraft)
        XCTAssertEqual(try Data(contentsOf: foreignManifest), foreignBytes)
    }

    func testExplicitDiscardWritesCanonicalEmptyWithoutResurrectingLegacyOrChangingActiveChat() async throws
    {
        let store = try isolatedDraftStore(), gate = Gate()
        gate.heldActions = []
        let model = try model(gate, directory: store.directory)
        let context = DraftContext.chat(connectionID: try XCTUnwrap(model.activeConnectionID), chatID: "a")
        _ = try corruptManifest(store, context)
        let identity = Data("\(context.connectionID):\(context.itemID)".utf8)
        let legacyKeys = [SHA256.hash(data: identity).map { String(format: "%02x", $0) }.joined(),
                          identity.base64EncodedString().replacingOccurrences(of: "/", with: "_")]
        let legacyBytes = try JSONEncoder().encode(ComposerDraft(text: "Old draft must never return"))
        for key in legacyKeys { try legacyBytes.write(to: store.directory.appendingPathComponent(key + ".json")) }
        _ = await model.openChat("b")
        model.draft.text = "Active b stays intact"
        let activeDraft = model.draft
        _ = model.loadNewChatDraft(context: context)
        let discarded = try XCTUnwrap(model.discardUnreadableDraft(context: context))
        XCTAssertEqual(discarded.text, "")
        XCTAssertEqual(model.draft, activeDraft)
        XCTAssertEqual(model.activeChatID, "b")
        XCTAssertEqual(try DraftStore(directory: store.directory).load(context).text, "")
        for key in legacyKeys
        { XCTAssertEqual(try Data(contentsOf: store.directory.appendingPathComponent(key + ".json")), legacyBytes) }
        _ = await model.openChat("a")
        XCTAssertEqual(model.draft.text, "")
        XCTAssertFalse(model.draftUnavailable)
    }

    func testExplicitDiscardOfNewChatDraftReturnsUsableEmptyWithoutChangingConversation() async throws
    {
        let store = try isolatedDraftStore(), gate = Gate()
        gate.heldActions = []
        let model = try model(gate, directory: store.directory)
        _ = await model.openChat("b")
        model.draft.text = "Conversation remains untouched"
        let activeDraft = model.draft
        let context = try XCTUnwrap(model.newDraftContext(projectID: "project"))
        _ = try corruptManifest(store, context)
        _ = model.loadNewChatDraft(context: context)
        var empty = try XCTUnwrap(model.discardUnreadableDraft(context: context))
        XCTAssertEqual(empty.text, "")
        XCTAssertFalse(model.isDraftUnavailable(context))
        XCTAssertEqual(model.draft, activeDraft)
        empty.text = "New project draft after confirmation"
        model.saveNewChatDraft(empty, context: context)
        XCTAssertEqual(try store.load(context), empty)
        XCTAssertEqual(model.draft, activeDraft)
    }

    func testExplicitReloadPreservesFailedFileAndOnlyUpdatesMatchingActiveDraft() async throws
    {
        let store = try isolatedDraftStore(), gate = Gate()
        gate.heldActions = []
        let model = try model(gate, directory: store.directory)
        let context = DraftContext.chat(connectionID: try XCTUnwrap(model.activeConnectionID), chatID: "a")
        let manifest = try corruptManifest(store, context)
        let unreadableBytes = try Data(contentsOf: manifest)
        _ = await model.openChat("a")
        model.draft.text = "Do not replace the editor on failed retry"
        let before = model.draft
        XCTAssertNil(model.reloadSavedDraft(context: context))
        XCTAssertTrue(model.draftUnavailable)
        XCTAssertEqual(model.draft, before)
        XCTAssertEqual(try Data(contentsOf: manifest), unreadableBytes)
        let restored = ComposerDraft(text: "Recovered from disk")
        try store.save(restored, in: context)
        XCTAssertEqual(model.reloadSavedDraft(context: context), restored)
        XCTAssertFalse(model.draftUnavailable)
        XCTAssertEqual(model.draft, restored)
        let other = DraftContext.chat(connectionID: context.connectionID, chatID: "b")
        let otherDraft = ComposerDraft(text: "Other context")
        try store.save(otherDraft, in: other)
        XCTAssertEqual(model.reloadSavedDraft(context: other), otherDraft)
        XCTAssertEqual(model.draft, restored)
        let foreign = DraftContext.chat(connectionID: "stale-connection", chatID: "a")
        try store.save(.init(text: "Foreign draft"), in: foreign)
        XCTAssertNil(model.reloadSavedDraft(context: foreign))
        XCTAssertEqual(model.draft, restored)
        XCTAssertEqual(try store.load(foreign).text, "Foreign draft")
    }

}
