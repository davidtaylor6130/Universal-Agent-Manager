import SwiftUI
import PhotosUI
import UniformTypeIdentifiers
import AVFoundation

struct ComposerView: View
{
    @Environment(\.scenePhase) private var scenePhase
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @Binding var draft: ComposerDraft
    var modelName: String
    var contextID = ""
    var isContextCurrent: (String) -> Bool = { _ in true }
    var forceExpanded = false
    var processing = false
    var sending = false
    var readOnly = false
    /// Set while a structured turn runs: what Send does, and onSendAlternate does the other action.
    var activeTurn: ActiveTurnSend? = nil
    var onSendAlternate: () -> Void = {}
    var onSend: () -> Void
    var onStop: () -> Void
    var onModels: () -> Void
    var onDraftChanged: () -> Void
    var onError: (String) -> Void
    /// Provider shown by the default model button and named by the placeholder ("Message Codex").
    var providerID = ""
    /// Mono context tab above the box, normally the chat's branch.
    var contextLabel = ""
    /// The mode word before the field (the chat's UAM agent), when available.
    var modeWord: AnyView? = nil
    /// Icon-only toolbar controls after attach; the default is a model button that calls onModels.
    var controls: AnyView? = nil
    @State private var focused = false
    @State private var filesOpen = false
    @State private var photosOpen = false
    @State private var cameraOpen = false
    @State private var photoItems: [PhotosPickerItem] = []
    @State private var importing = false
    @State private var attachmentNotice: String?
    @State private var importEpoch = UUID()
    @State private var speech = SpeechInput()
    @State private var dictationTask: Task<Void, Never>?
    @State private var dictationAttempt = UUID()
    @State private var dictationPrefix = ""
    @State private var dictationAppliedText = ""
    @State private var dictationContext = ""

    private var expanded: Bool { speech.isActive || forceExpanded || focused || !draft.text.isEmpty || !draft.attachments.isEmpty }
    private var canSend: Bool { !draft.text.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty || !draft.attachments.isEmpty }
    private var radius: CGFloat { UAMTheme.Radius.xl }

    // The UAM composer: one rounded box with a mono context tab, a field row (mode word + message)
    // and a toolbar of icon-only square buttons whose details live in menus.
    var body: some View
    {
        VStack(alignment: .leading, spacing: 0)
        {
            if !contextLabel.isEmpty
            {
                HStack(spacing: 6)
                {
                    BranchGlyph(size: 11)
                    Text(contextLabel).font(.uamMono(11, relativeTo: .caption2)).lineLimit(1).truncationMode(.middle)
                }.foregroundStyle(.secondary).padding(.horizontal, 9).frame(minHeight: 22)
                    .glassEffect(.regular, in: UnevenRoundedRectangle(topLeadingRadius: UAMTheme.Radius.sm, topTrailingRadius: UAMTheme.Radius.sm))
                    .padding(.leading, 12).padding(.trailing, 60)
                    .accessibilityElement(children: .combine).accessibilityLabel("Branch \(contextLabel)")
            }
            VStack(alignment: .leading, spacing: 0)
            {
                if !draft.attachments.isEmpty
                {
                    attachmentStrip.padding(.horizontal, 10).padding(.top, 10)
                    if let attachmentNotice
                    { Text(attachmentNotice).font(.caption).foregroundStyle(.secondary).padding(.horizontal, 14).padding(.top, 6) }
                }
                // The mode word and the message share the reading size and the first line's centre,
                // so "Build" sits on the same baseline as the placeholder.
                HStack(alignment: .composerFirstLine, spacing: 8)
                {
                    if let modeWord { modeWord.frame(height: 32) }
                    editor.padding(.vertical, 8)
                        .alignmentGuide(.composerFirstLine) { _ in 8 + 2 + UAMTheme.readingUIFont.lineHeight / 2 }
                }.padding(.horizontal, 12)
                if let activeTurn, canSend { activeTurnRow(activeTurn).padding(.horizontal, 6) }
                if importing { ProgressView("Adding attachment…").font(.caption).padding(.horizontal, 14).padding(.bottom, 6) }
                if speech.isActive
                {
                    HStack(spacing: 8)
                    {
                        if speech.isStarting || speech.isFinishing { ProgressView().controlSize(.mini) }
                        else { Image(systemName: "waveform").foregroundStyle(UAMTheme.accent) }
                        Text(speech.isStarting ? "Allow microphone and speech access" : speech.isFinishing ? "Finishing dictation…" : "Listening on this iPhone · Tap mic to stop")
                    }.font(.caption).foregroundStyle(.secondary).padding(.horizontal, 14).padding(.bottom, 6).accessibilityElement(children: .combine)
                }
                Rectangle().fill(UAMTheme.line).frame(height: 0.5)
                HStack(spacing: 0)
                {
                    attachmentButton
                    if let controls { controls }
                    else
                    {
                        Button(action: onModels) { ComposerIcon { ProviderMark(id: providerID, size: 16) } }.buttonStyle(.plain)
                            .accessibilityLabel("Model").accessibilityValue(modelName.isEmpty ? "Choose model" : shortModelName(modelName))
                    }
                    Spacer(minLength: 0)
                    microphone
                    sendButton
                }.padding(.horizontal, 2).padding(.vertical, -3)
            }
            .glassEffect(.regular, in: .rect(cornerRadius: radius))
        }
        .frame(maxWidth: 720)
        .padding(.horizontal, 10).padding(.bottom, 6)
        .frame(maxWidth: .infinity)
        .disabled(readOnly)
        .photosPicker(isPresented: $photosOpen, selection: $photoItems, maxSelectionCount: 8, matching: .images, preferredItemEncoding: .current)
        .fileImporter(isPresented: $filesOpen, allowedContentTypes: [.item], allowsMultipleSelection: true) { result in
            Task { await importFiles(result) }
        }
        .sheet(isPresented: $cameraOpen) { CameraPhotoPicker { image in
            guard isContextCurrent(contextID) else { return }
            guard let data = image.jpegData(compressionQuality: 0.95) else { onError("The camera photo could not be read."); return }
            addAttachment(ComposerAttachment(name: "Photo-\(Int(Date.now.timeIntervalSince1970)).jpg", mimeType: "image/jpeg", data: data))
        }.ignoresSafeArea() }
        .onChange(of: photoItems) { _, items in Task { await importPhotos(items) } }
        .onChange(of: draft.text) {
            if speech.isActive, draft.text != dictationAppliedText { stopDictation() }
            onDraftChanged()
        }
        .onChange(of: speech.transcript) { _, text in applyDictation(text) }
        .onChange(of: speech.error) { _, message in if let message { onError(message); speech.error = nil } }
        .onChange(of: contextID) { attachmentNotice = nil; stopDictation() }
        .onChange(of: readOnly) { if readOnly { stopDictation() } }
        .onChange(of: scenePhase) { _, phase in if phase == .background { stopDictation() } }
        .onReceive(NotificationCenter.default.publisher(for: AVAudioSession.interruptionNotification)) { _ in stopDictation() }
        .onChange(of: draft.attachments.count) { onDraftChanged() }
        .onDisappear { importEpoch = UUID(); importing = false; stopDictation() }
        .animation(reduceMotion ? nil : .snappy(duration: 0.18), value: expanded)
    }

    private var editor: some View
    {
        ZStack(alignment: .topLeading)
        {
            if draft.text.isEmpty
            {
                Text(readOnly ? "Read-only chat" : providerID.isEmpty ? "Ask anything…" : "Message \(providerName(providerID))").foregroundStyle(.secondary)
                    .readingFont().padding(.top, 2).allowsHitTesting(false)
            }
            GrowingComposerText(text: $draft.text, focused: $focused)
                .frame(minHeight: forceExpanded ? 52 : 20, maxHeight: 120)
                .fixedSize(horizontal: false, vertical: true)
                .accessibilityIdentifier("composerInput")
        }
    }

    private var attachmentButton: some View
    {
        Menu
        {
            Button("Choose files", systemImage: "folder") { filesOpen = true }
            Button("Photo library", systemImage: "photo") { photosOpen = true }
            if UIImagePickerController.isSourceTypeAvailable(.camera)
            { Button("Take photo", systemImage: "camera") { cameraOpen = true } }
        } label: {
            Image(systemName: "plus").font(.system(size: 14, weight: .semibold)).foregroundStyle(.white)
                .frame(width: 28, height: 28).background(UAMTheme.accent, in: .rect(cornerRadius: UAMTheme.Radius.md))
                .frame(width: 44, height: 44).contentShape(.rect(cornerRadius: UAMTheme.Radius.md))
        }
        .accessibilityLabel("Add attachment").accessibilityIdentifier("addAttachment").disabled(sending || importing || speech.isActive)
    }

    private var microphone: some View
    {
        Button
        {
            if speech.isStarting { stopDictation() }
            else if speech.isActive { speech.finish() }
            else
            {
                guard dictationTask == nil else { return }
                focused = false
                dictationContext = contextID
                dictationPrefix = draft.text
                dictationAppliedText = draft.text
                let attempt = UUID()
                dictationAttempt = attempt
                dictationTask = Task {
                    defer { if dictationAttempt == attempt { dictationTask = nil } }
                    guard !Task.isCancelled, dictationAttempt == attempt, isContextCurrent(dictationContext) else { return }
                    await speech.start()
                }
            }
        } label: {
            Image(systemName: speech.isRecording ? "mic.fill" : "mic")
                .font(.system(size: 15)).foregroundStyle(speech.isRecording ? UAMTheme.accent : .secondary)
                .frame(width: 44, height: 44).contentShape(.rect(cornerRadius: UAMTheme.Radius.md))
        }.buttonStyle(.plain)
            .accessibilityLabel(speech.isActive ? "Stop dictation" : "Dictate a message on this iPhone")
            .accessibilityIdentifier("dictateMessage")
            .disabled(sending || importing || speech.isFinishing)
    }

    private func stopDictation()
    {
        dictationAttempt = UUID()
        dictationTask?.cancel(); dictationTask = nil
        speech.stop()
    }

    private func applyDictation(_ text: String)
    {
        guard !text.isEmpty else { return }
        guard isContextCurrent(dictationContext), dictationContext == contextID,
              draft.text == dictationAppliedText else { stopDictation(); return }
        let separator = dictationPrefix.isEmpty || dictationPrefix.last?.isWhitespace == true ? "" : " "
        let updated = dictationPrefix + separator + text
        dictationAppliedText = updated
        draft.text = updated
    }

    /// Names what Send will do in the running turn and keeps a labelled button for the other action.
    private func activeTurnRow(_ activeTurn: ActiveTurnSend) -> some View
    {
        HStack(spacing: 8)
        {
            Text("Send: " + activeTurn.label).font(.caption).foregroundStyle(.secondary).lineLimit(1)
            Spacer(minLength: 0)
            Button(activeTurn.alternateLabel) { focused = false; onSendAlternate() }
                .font(.caption.weight(.semibold)).frame(minHeight: 44)
                .disabled(sending || importing || speech.isActive)
                .accessibilityIdentifier("sendAlternate")
        }.padding(.horizontal, 8)
    }

    private var sendButton: some View
    {
        Button
        {
            if processing && !canSend { onStop() }
            else { focused = false; onSend() }
        } label: {
            let stop = processing && !canSend
            ZStack
            {
                RoundedRectangle(cornerRadius: UAMTheme.Radius.md).fill(stop ? Color.red.opacity(0.17) : canSend ? UAMTheme.accent : UAMTheme.accentSoft)
                if sending { ProgressView().tint(.white) }
                else if stop { RoundedRectangle(cornerRadius: 2).fill(.red).frame(width: 10, height: 10) }
                else { Image(systemName: "arrow.up").font(.system(size: 14, weight: .semibold)).foregroundStyle(canSend ? .white : UAMTheme.accent) }
            }.frame(width: 28, height: 28).padding(8).contentShape(.rect(cornerRadius: UAMTheme.Radius.md))
        }.buttonStyle(.plain).disabled(sending || importing || speech.isActive || (!canSend && !processing))
            .accessibilityLabel(processing && !canSend ? "Stop response" : activeTurn?.label ?? (processing ? "Queue message" : "Send message"))
            .accessibilityIdentifier("sendMessage")
    }

    private var attachmentStrip: some View
    {
        ScrollView(.horizontal)
        {
            HStack(spacing: 8)
            {
                ForEach(draft.attachments) { attachment in
                    HStack(spacing: 8)
                    {
                        if attachment.isImage, let image = UIImage(data: attachment.data)
                        { Image(uiImage: image).resizable().scaledToFill().frame(width: 38, height: 38).clipShape(.rect(cornerRadius: 7)) }
                        else { Image(systemName: "doc").frame(width: 28) }
                        VStack(alignment: .leading, spacing: 2)
                        {
                            Text(attachment.name).font(.caption).lineLimit(1).truncationMode(.middle)
                            HStack(spacing: 5)
                            {
                                let fileType = (attachment.name as NSString).pathExtension.uppercased()
                                if !fileType.isEmpty
                                { Text(String(fileType.prefix(8))).font(.caption2.weight(.semibold)) }
                                Text(attachment.sizeLabel).font(.caption2)
                            }.foregroundStyle(.secondary)
                        }.frame(maxWidth: 135, alignment: .leading)
                        Button { draft.attachments.removeAll { $0.id == attachment.id }; attachmentNotice = nil } label: { Image(systemName: "xmark.circle.fill").foregroundStyle(.secondary).frame(width: 44, height: 44).contentShape(Rectangle()) }.accessibilityLabel("Remove \(attachment.name)")
                    }.padding(8).background(UAMTheme.surface, in: .rect(cornerRadius: UAMTheme.Radius.lg))
                }
            }
        }.scrollIndicatorsFlash(trigger: draft.attachments.count)
            .accessibilityIdentifier("draftAttachments")
    }

    private func addAttachment(_ attachment: ComposerAttachment)
    {
        do
        {
            draft.attachments = try AttachmentPreparation.appending([attachment], to: draft.attachments)
            onDraftChanged()
        }
        catch { onError(error.localizedDescription) }
    }

    private func importFiles(_ result: Result<[URL], Error>) async
    {
        let epoch = UUID()
        importEpoch = epoch
        let context = contextID
        importing = true
        defer { if importEpoch == epoch { importing = false } }
        do
        {
            for url in try result.get()
            {
                guard importEpoch == epoch, isContextCurrent(context) else { return }
                let prepared = try await Task.detached(priority: .userInitiated) {
                    try AttachmentPreparation.prepare(AttachmentPreparation.readFile(url))
                }.value
                guard importEpoch == epoch, isContextCurrent(context) else { return }
                draft.attachments = try AttachmentPreparation.appending(prepared, to: draft.attachments)
                if prepared.count == 2 { attachmentNotice = AttachmentPreparation.preservationNotice }
                onDraftChanged()
            }
        }
        catch { if importEpoch == epoch, isContextCurrent(context) { onError(error.localizedDescription) } }
    }

    private func importPhotos(_ items: [PhotosPickerItem]) async
    {
        guard !items.isEmpty else { return }
        let epoch = UUID()
        importEpoch = epoch
        let context = contextID
        importing = true
        defer { if importEpoch == epoch { importing = false; photoItems = [] } }
        do
        {
            for item in items
            {
                guard let data = try await item.loadTransferable(type: Data.self) else { throw MobileError.message("This photo could not be loaded. Try another image.") }
                guard importEpoch == epoch, isContextCurrent(context) else { return }
                let type = item.supportedContentTypes.first ?? .image
                let attachment = ComposerAttachment(name: "Image-\(UUID().uuidString.prefix(8)).\(type.preferredFilenameExtension ?? "jpg")", mimeType: type.preferredMIMEType ?? "image/jpeg", data: data)
                let prepared = try await Task.detached(priority: .userInitiated) { try AttachmentPreparation.prepare(attachment) }.value
                guard importEpoch == epoch, isContextCurrent(context) else { return }
                draft.attachments = try AttachmentPreparation.appending(prepared, to: draft.attachments)
                if prepared.count == 2 { attachmentNotice = AttachmentPreparation.preservationNotice }
                onDraftChanged()
            }
        }
        catch { if importEpoch == epoch, isContextCurrent(context) { onError(error.localizedDescription) } }
    }
}

struct GrowingComposerText: UIViewRepresentable
{
    @Binding var text: String
    @Binding var focused: Bool
    func makeCoordinator() -> Coordinator { Coordinator(self) }
    func makeUIView(context: Context) -> UITextView
    {
        let view = UITextView()
        view.font = UAMTheme.readingUIFont
        view.adjustsFontForContentSizeCategory = true
        view.backgroundColor = .clear
        view.textColor = .label
        view.tintColor = UIColor(UAMTheme.accent)
        view.textContainerInset = UIEdgeInsets(top: 2, left: 0, bottom: 2, right: 0)
        view.textContainer.lineFragmentPadding = 0
        view.isScrollEnabled = false
        view.delegate = context.coordinator
        view.accessibilityLabel = "Message"
        view.accessibilityIdentifier = "composerInput"
        view.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        view.setContentHuggingPriority(.required, for: .vertical)
        return view
    }
    func updateUIView(_ view: UITextView, context: Context)
    {
        context.coordinator.parent = self
        if view.text != text { view.text = text }
        let coordinator = context.coordinator
        if focused != view.isFirstResponder
        {
            Task { @MainActor [weak view, weak coordinator] in
                guard let view, let coordinator else { return }
                if coordinator.parent.focused && !view.isFirstResponder { view.becomeFirstResponder() }
                if !coordinator.parent.focused && view.isFirstResponder { view.resignFirstResponder() }
            }
        }
    }
    func sizeThatFits(_ proposal: ProposedViewSize, uiView: UITextView, context: Context) -> CGSize?
    {
        guard let width = proposal.width, width > 0 else { return nil }
        let size = uiView.sizeThatFits(CGSize(width: width, height: .greatestFiniteMagnitude))
        uiView.isScrollEnabled = size.height > 120
        let line = ceil((uiView.font ?? UAMTheme.readingUIFont).lineHeight) + 4
        return CGSize(width: width, height: min(120, max(line, size.height)))
    }
    @MainActor final class Coordinator: NSObject, UITextViewDelegate
    {
        var parent: GrowingComposerText
        init(_ parent: GrowingComposerText) { self.parent = parent }
        func textViewDidChange(_ textView: UITextView) { parent.text = textView.text }
        func textViewDidBeginEditing(_ textView: UITextView) { parent.focused = true }
        func textViewDidEndEditing(_ textView: UITextView) { parent.focused = false }
    }
}

private struct CameraPhotoPicker: UIViewControllerRepresentable
{
    @Environment(\.dismiss) private var dismiss
    var onPhoto: (UIImage) -> Void
    func makeCoordinator() -> Coordinator { Coordinator(self) }
    func makeUIViewController(context: Context) -> UIImagePickerController
    {
        let picker = UIImagePickerController(); picker.sourceType = .camera; picker.delegate = context.coordinator; return picker
    }
    func updateUIViewController(_ controller: UIImagePickerController, context: Context) { }
    @MainActor final class Coordinator: NSObject, UINavigationControllerDelegate, UIImagePickerControllerDelegate
    {
        let parent: CameraPhotoPicker
        init(_ parent: CameraPhotoPicker) { self.parent = parent }
        func imagePickerControllerDidCancel(_ picker: UIImagePickerController) { parent.dismiss() }
        func imagePickerController(_ picker: UIImagePickerController, didFinishPickingMediaWithInfo info: [UIImagePickerController.InfoKey: Any])
        { if let image = info[.originalImage] as? UIImage { parent.onPhoto(image) }; parent.dismiss() }
    }
}

extension VerticalAlignment
{
    private enum ComposerFirstLine: AlignmentID
    { static func defaultValue(in context: ViewDimensions) -> CGFloat { context[VerticalAlignment.center] } }
    /// The centre of the composer's first text line.
    static let composerFirstLine = VerticalAlignment(ComposerFirstLine.self)
}
