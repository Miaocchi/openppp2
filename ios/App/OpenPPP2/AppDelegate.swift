import UIKit

@main
final class AppDelegate: UIResponder, UIApplicationDelegate {
    var window: UIWindow?

    func application(
        _ application: UIApplication,
        didFinishLaunchingWithOptions launchOptions: [UIApplication.LaunchOptionsKey: Any]?
    ) -> Bool {
        TelemetryIdentity.installIfNeeded()
        CrashReporter.install(process: .app)

        VPNController.shared.recoverStaleTunnelState()
        VPNController.shared.syncActiveProfileToSystemPreferences()
        return true
    }

    func application(
        _ application: UIApplication,
        configurationForConnecting connectingSceneSession: UISceneSession,
        options: UIScene.ConnectionOptions
    ) -> UISceneConfiguration {
        let configuration = UISceneConfiguration(
            name: "Default Configuration",
            sessionRole: connectingSceneSession.role
        )
        configuration.delegateClass = SceneDelegate.self
        return configuration
    }

    func application(
        _ app: UIApplication,
        open url: URL,
        options: [UIApplication.OpenURLOptionsKey: Any] = [:]
    ) -> Bool {
        let root = window?.rootViewController
            ?? app.connectedScenes
                .compactMap { ($0.delegate as? SceneDelegate)?.window?.rootViewController }
                .first
        return (root as? ViewController)?.handleDebugURL(url) ?? false
    }
}
