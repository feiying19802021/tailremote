import AppKit
import Foundation

enum AITroubleshoot {
    static let skillURL = "https://tailremote.com/SKILL.md"

    static func redact(_ text: String) -> String {
        guard let regex = try? NSRegularExpression(
            pattern: #"(?i)\btoken=[^\s&'"`,;)\]]+"#
        ) else {
            return text
        }
        let range = NSRange(text.startIndex..<text.endIndex, in: text)
        return regex.stringByReplacingMatches(in: text, options: [], range: range, withTemplate: "token=<redacted>")
    }

    static var platformDescription: String {
        let v = ProcessInfo.processInfo.operatingSystemVersion
        #if arch(arm64)
        let arch = "arm64"
        #else
        let arch = "x86_64"
        #endif
        return "macOS \(v.majorVersion).\(v.minorVersion).\(v.patchVersion) (\(arch))"
    }

    static var appVersion: String {
        (Bundle.main.infoDictionary?["CFBundleShortVersionString"] as? String) ?? "1.0.0"
    }

    static func buildPrompt(
        context: String,
        error: String,
        status: String,
        langCode: String,
        platform: String = platformDescription,
        version: String = appVersion
    ) -> String {
        let isZh = langCode == "zh-Hans" || langCode == "zh-Hant"
        let cleanContext = redact(context)
        let cleanError = redact(error)
        let cleanStatus = redact(status)
        if isZh {
            return """
            参考 \(skillURL) 排查以下问题：
            平台: \(platform)
            版本: \(version)
            场景: \(cleanContext)
            错误: \(cleanError)
            状态: \(cleanStatus)
            """
        }
        return """
        Troubleshoot this issue using \(skillURL):
        Platform: \(platform)
        Version: \(version)
        Context: \(cleanContext)
        Error: \(cleanError)
        Status: \(cleanStatus)
        """
    }

    @MainActor
    static func copyPrompt(context: String, error: String, status: String) {
        let prompt = buildPrompt(
            context: context,
            error: error,
            status: status,
            langCode: AppLanguage.shared.resolvedCode
        )
        NSPasteboard.general.clearContents()
        NSPasteboard.general.setString(prompt, forType: .string)
    }

    /// Returns true for simple prerequisite prompts that have one clear user action
    /// (start the EasyTier node, or give the overlay a virtual address / a peer).
    static func isSimpleOverlayPrerequisite(_ error: String) -> Bool {
        EasyTierAccess.AccessError.diagnostics.contains(error)
            || error == EasyTierAccess.AccessError.reconnecting.errorDescription
            || error.contains("easytier-cli")
            || error.contains(EasyTierConfig.installedBinaryDirectory)
    }
}
