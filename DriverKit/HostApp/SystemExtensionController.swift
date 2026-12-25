import Foundation
import SystemExtensions

let kDextBundleID = kUSBDriverDextBundleID

@MainActor
final class SystemExtensionController: NSObject, @preconcurrency OSSystemExtensionRequestDelegate {
    private var pending: OSSystemExtensionRequest?
    private let report: (String) -> Void
    private let completion: (Bool) -> Void

    init(report: @escaping (String) -> Void, completion: @escaping (Bool) -> Void = { _ in }) {
        self.report = report
        self.completion = completion
    }

    private func submit(_ request: OSSystemExtensionRequest) {
        guard pending == nil else {
            report("An extension request is already in progress.")
            return
        }
        pending = request
        request.delegate = self
        OSSystemExtensionManager.shared.submitRequest(request)
    }

    func activate() {
        submit(.activationRequest(forExtensionWithIdentifier: kDextBundleID, queue: .main))
    }

    func deactivate() {
        submit(.deactivationRequest(forExtensionWithIdentifier: kDextBundleID, queue: .main))
    }

    func status() {
        let host = Bundle.main.bundleURL.resolvingSymlinksInPath()
        let installed = host.pathExtension == "app" && host.path.hasPrefix("/Applications/")
        report("Host bundle \(host.path)")
        report("Installed in /Applications: \(installed ? "yes" : "no")")
        let url = host.appending(path: "Contents/Library/SystemExtensions/\(kDextBundleID).dext")
        if let bundle = Bundle(url: url), let version = bundle.infoDictionary?["CFBundleVersion"] {
            report("Embedded extension \(bundle.bundleIdentifier ?? "unknown") build \(version) at \(url.path)")
        } else {
            report("Missing extension bundle at \(url.path)")
        }
        report("Querying OSSystemExtensionManager for \(kDextBundleID)")
        submit(.propertiesRequest(forExtensionWithIdentifier: kDextBundleID, queue: .main))
    }

    func request(_ request: OSSystemExtensionRequest, actionForReplacingExtension existing: OSSystemExtensionProperties,
                 withExtension extensionProperties: OSSystemExtensionProperties) -> OSSystemExtensionRequest.ReplacementAction {
        .replace
    }

    func requestNeedsUserApproval(_ request: OSSystemExtensionRequest) {
        report("Open System Settings → Privacy & Security → Driver Extensions and approve \(request.identifier).")
    }

    private func finish(_ request: OSSystemExtensionRequest, message: String, success: Bool) {
        guard pending === request else { return }
        pending = nil
        report(message)
        completion(success)
    }

    func request(_ request: OSSystemExtensionRequest, foundProperties properties: [OSSystemExtensionProperties]) {
        let details = properties.map {
            "\($0.bundleIdentifier) \($0.bundleShortVersion) (\($0.bundleVersion)) at \($0.url.path) " +
            "enabled=\($0.isEnabled) awaitingApproval=\($0.isAwaitingUserApproval) uninstalling=\($0.isUninstalling)"
        }
        finish(request, message: details.isEmpty ? "No registered extension found." : details.joined(separator: "\n"),
               success: true)
    }

    func request(_ request: OSSystemExtensionRequest, didFinishWithResult result: OSSystemExtensionRequest.Result) {
        switch result {
        case .completed:
            finish(request, message: "Extension request completed.", success: true)
        case .willCompleteAfterReboot:
            finish(request, message: "Extension request will complete after reboot.", success: true)
        @unknown default:
            finish(request, message: "Unknown extension result \(result.rawValue).", success: false)
        }
    }

    func request(_ request: OSSystemExtensionRequest, didFailWithError error: Error) {
        let failure = error as NSError
        finish(request, message: "\(failure.domain) (\(failure.code)) \(failure.localizedDescription)", success: false)
    }
}
