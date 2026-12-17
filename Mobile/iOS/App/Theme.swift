import SwiftUI

/// Native equivalents of the desktop Focus theme; semantic colours adapt to light mode.
enum UAMTheme
{
    static let accent = Color(red: 207 / 255, green: 117 / 255, blue: 56 / 255)
    static let background = adaptive(dark: 0x0b0c0f, light: 0xf7f8fa)
    static let surface = adaptive(dark: 0x171a21, light: 0xffffff)
    static let raised = adaptive(dark: 0x20242d, light: 0xebeef3)
    static let muted = Color.secondary
    static let gold = adaptive(dark: 0xd1a85e, light: 0xb8913f)
    /// "Needs input" orange, distinct from the accent.
    static let orange = adaptive(dark: 0xff9f0a, light: 0xe8890c)
    static let green = adaptive(dark: 0x30d158, light: 0x34c759)
    /// Accent wash for the user bubble, selected tab and a row that needs attention.
    static let accentSoft = Color(uiColor: UIColor { $0.userInterfaceStyle == .dark
        ? UIColor(red: 207 / 255, green: 117 / 255, blue: 56 / 255, alpha: 0.18)
        : UIColor(red: 207 / 255, green: 117 / 255, blue: 56 / 255, alpha: 0.14) })
    /// Filter boxes and other solid square controls.
    static let control = adaptive(dark: 0x14161b, light: 0xffffff)
    static let line = Color(uiColor: .separator)
    /// Dense reading size for messages, tables and the composer: 14 points at the default
    /// text size, scaling with Dynamic Type like the subheadline style. SwiftUI text uses
    /// `readingFont()`; UIKit text uses this font.
    static let readingSize: CGFloat = 14
    static var readingUIFont: UIFont { UIFontMetrics(forTextStyle: .subheadline).scaledFont(for: .systemFont(ofSize: readingSize)) }

    /// Desktop radius scale. Controls are rounded squares; only status and unread dots stay round.
    enum Radius
    {
        static let xs: CGFloat = 5
        static let sm: CGFloat = 8
        static let md: CGFloat = 10
        static let lg: CGFloat = 12
        static let xl: CGFloat = 14
    }

    private static func adaptive(dark: UInt32, light: UInt32) -> Color
    {
        Color(uiColor: UIColor { traits in
            let hex = traits.userInterfaceStyle == .dark ? dark : light
            return UIColor(red: CGFloat((hex >> 16) & 255) / 255,
                           green: CGFloat((hex >> 8) & 255) / 255,
                           blue: CGFloat(hex & 255) / 255, alpha: 1)
        })
    }
}

extension Font
{
    /// JetBrains Mono, the desktop's developer font, for branches, paths, times, models, labels and code.
    /// Scales with Dynamic Type relative to `style`.
    static func uamMono(_ size: CGFloat, weight: Font.Weight = .regular, relativeTo style: Font.TextStyle = .body) -> Font
    {
        let name = weight == .semibold || weight == .bold ? "JetBrainsMono-SemiBold" : weight == .medium ? "JetBrainsMono-Medium" : "JetBrainsMono-Regular"
        return .custom(name, size: size, relativeTo: style)
    }
}

/// The desktop's git branch glyph (a trunk, a tip and a curved branch), stroked like SF Symbols.
struct BranchGlyph: View
{
    var size: CGFloat = 15
    var body: some View
    {
        Canvas { context, canvas in
            let k = canvas.width / 24
            var path = Path()
            path.move(to: CGPoint(x: 6 * k, y: 3 * k)); path.addLine(to: CGPoint(x: 6 * k, y: 15 * k))
            path.addEllipse(in: CGRect(x: 15 * k, y: 3 * k, width: 6 * k, height: 6 * k))
            path.addEllipse(in: CGRect(x: 3 * k, y: 15 * k, width: 6 * k, height: 6 * k))
            path.move(to: CGPoint(x: 18 * k, y: 9 * k))
            path.addQuadCurve(to: CGPoint(x: 9 * k, y: 18 * k), control: CGPoint(x: 18 * k, y: 18 * k))
            context.stroke(path, with: .foreground, style: StrokeStyle(lineWidth: 1.8 * k, lineCap: .round, lineJoin: .round))
        }.frame(width: size, height: size).accessibilityHidden(true)
    }
}

/// Uppercase letter-spaced mono section label (ACTIVE CHATS), as on the desktop sidebar.
struct SectionLabel: View
{
    let text: String
    var body: some View
    {
        Text(text.uppercased()).font(.uamMono(10.5, weight: .medium, relativeTo: .caption2)).tracking(1.1)
            .foregroundStyle(.secondary)
    }
}

/// A square glass icon button (Liquid Glass with desktop corners) with a 44-point hit area.
struct GlassIconButton: View
{
    let title: String
    let symbol: String
    var tint: Color = .primary
    var action: () -> Void

    var body: some View
    {
        Button(action: action)
        {
            Image(systemName: symbol).font(.system(size: 20, weight: .regular))
                .foregroundStyle(tint).frame(width: 46, height: 46).contentShape(.rect)
        }
        .buttonStyle(.plain)
        .glassEffect(.regular.interactive(), in: .rect(cornerRadius: UAMTheme.Radius.lg))
        .accessibilityLabel(title)
    }
}

struct EmptyContent: View
{
    let title: String
    let message: String
    var symbol: String = "bubble.left.and.bubble.right"

    var body: some View
    {
        VStack(spacing: 12)
        {
            Image(systemName: symbol).font(.system(size: 32)).foregroundStyle(.secondary)
            Text(title).font(.title3.weight(.semibold))
            Text(message).font(.subheadline).foregroundStyle(.secondary)
                .multilineTextAlignment(.center).frame(maxWidth: 310)
        }
        .padding(28).frame(maxWidth: .infinity)
    }
}

struct ProviderMark: View
{
    let id: String
    var size: CGFloat = 19
    var body: some View
    {
        Group
        {
            if let brand
            {
                Image("Provider-" + brand).resizable()
                    // OpenCode is a two-tone mark; its appearance-aware vector asset must retain both fills.
                    .renderingMode(["codex", "copilot"].contains(brand) ? .template : .original)
                    .scaledToFit().frame(width: size, height: size)
            }
            else { Image(systemName: "circle.hexagongrid").font(.system(size: size, weight: .medium)) }
        }.foregroundStyle(.secondary).accessibilityLabel(providerName(id))
    }
    private var brand: String?
    {
        ["claude", "gemini", "copilot", "antigravity", "opencode", "codex"].first { id.contains($0) }
    }
}

func providerName(_ id: String) -> String
{
    if id.contains("claude") { return "Claude" }
    if id.contains("gemini") { return "Gemini" }
    if id.contains("copilot") { return "GitHub Copilot" }
    if id.contains("antigravity") { return "Antigravity" }
    if id.contains("opencode") { return "OpenCode" }
    if id.contains("codex") { return "Codex" }
    return id.isEmpty ? "Provider" : id
}

/// Bottom bars (tab bar, composer) sit close to the screen edge like other dense iPhone apps.
/// The bar is a bottom safe-area inset that keeps `gap` above the screen edge, moving into the
/// home-indicator area; with a software keyboard shown it rests on the keyboard instead.
/// Both insets are measured from geometry, so rotation, launch and keyboard animation follow.
struct BottomChrome<Bar: View>: ViewModifier
{
    var spacing: CGFloat
    var gap: CGFloat
    var bar: Bar
    @State private var totalInset: CGFloat = 0
    @State private var containerInset: CGFloat = 0

    private var keyboardShown: Bool { totalInset > containerInset + 1 }
    private var offset: CGFloat { keyboardShown ? 0 : gap - containerInset }

    func body(content: Content) -> some View
    {
        content
            .safeAreaInset(edge: .bottom, spacing: spacing) { bar.padding(.bottom, offset) }
            .onGeometryChange(for: CGFloat.self) { $0.safeAreaInsets.bottom } action: { value in
                // The window's inset excludes the keyboard, so comparing the two tells them apart.
                let container = Self.windowBottomInset ?? containerInset
                withAnimation(.easeOut(duration: 0.2)) { totalInset = value; containerInset = container }
            }
            .task { if let inset = Self.windowBottomInset { containerInset = inset } }
    }

    @MainActor private static var windowBottomInset: CGFloat?
    {
        let scenes = UIApplication.shared.connectedScenes.compactMap { $0 as? UIWindowScene }
        let scene = scenes.first { $0.activationState == .foregroundActive } ?? scenes.first
        return scene?.keyWindow?.safeAreaInsets.bottom
    }
}

/// The dense reading size, rescaled whenever Dynamic Type changes.
private struct ReadingFont: ViewModifier
{
    @ScaledMetric(relativeTo: .subheadline) private var size = UAMTheme.readingSize
    var weight: Font.Weight
    func body(content: Content) -> some View { content.font(.system(size: size, weight: weight)) }
}

extension View
{
    func readingFont(weight: Font.Weight = .regular) -> some View { modifier(ReadingFont(weight: weight)) }

    /// Keeps a 44-point touch target around a denser row without growing its layout.
    func denseHitArea(height: CGFloat = 30) -> some View
    {
        let extra = max(0, (44 - height) / 2)
        return padding(.vertical, extra).contentShape(Rectangle()).padding(.vertical, -extra)
    }
}

extension View
{
    func bottomChrome<Bar: View>(spacing: CGFloat = 0, gap: CGFloat, @ViewBuilder bar: () -> Bar) -> some View
    {
        modifier(BottomChrome(spacing: spacing, gap: gap, bar: bar()))
    }
}
