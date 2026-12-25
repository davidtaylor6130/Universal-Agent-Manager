import SwiftUI

@main
struct UAMApp: App
{
    @State private var model = MobileAppModel()
    @AppStorage("uam.appearance") private var appearance = "dark"

    var body: some Scene
    {
        WindowGroup
        {
            // Bordered buttons follow the desktop radius scale instead of capsules.
            HomeView().environment(model).tint(UAMTheme.accent)
                .buttonBorderShape(.roundedRectangle(radius: UAMTheme.Radius.md))
                .preferredColorScheme(appearance == "system" ? nil : appearance == "light" ? .light : .dark)
                .onOpenURL { model.pendingPairingURL = $0 }
        }
    }
}
