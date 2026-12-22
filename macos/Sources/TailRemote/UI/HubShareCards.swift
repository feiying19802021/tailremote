import AppKit
import CoreImage.CIFilterBuiltins
import QuartzCore

// MARK: - QR Code Generator

enum QRCodeImage {
    private static let context = CIContext()

    static func make(from string: String) -> NSImage? {
        let filter = CIFilter.qrCodeGenerator()
        filter.message = string.data(using: .utf8)!
        filter.correctionLevel = "L"
        guard let output = filter.outputImage else { return nil }
        let extent = output.extent.integral
        let n = Int(extent.width)
        guard n >= 21, n == Int(extent.height) else { return nil }

        // Render 1-pixel-per-module bitmap (top-down RGBA8) to read module matrix.
        var pixels = [UInt8](repeating: 255, count: n * n * 4)
        context.render(
            output,
            toBitmap: &pixels,
            rowBytes: n * 4,
            bounds: extent,
            format: .RGBA8,
            colorSpace: CGColorSpaceCreateDeviceRGB()
        )

        // Crop CoreImage's outer quiet zone to the active QR module bounds.
        var minX = n, maxX = -1, minY = n, maxY = -1
        for y in 0..<n {
            for x in 0..<n where pixels[(y * n + x) * 4] < 128 {
                if x < minX { minX = x }
                if x > maxX { maxX = x }
                if y < minY { minY = y }
                if y > maxY { maxY = y }
            }
        }
        let q = maxX - minX + 1
        guard q >= 21, q == (maxY - minY + 1) else { return nil }

        let canvasSize: CGFloat = 352 // 4x of 88pt
        let m = canvasSize / CGFloat(q)
        guard let cgCtx = CGContext(
            data: nil,
            width: Int(canvasSize),
            height: Int(canvasSize),
            bitsPerComponent: 8,
            bytesPerRow: 0,
            space: CGColorSpaceCreateDeviceRGB(),
            bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue
        ) else { return nil }

        cgCtx.setAllowsAntialiasing(true)
        cgCtx.setShouldAntialias(true)
        let fg = CGColor(srgbRed: 0.11, green: 0.11, blue: 0.13, alpha: 1.0)
        cgCtx.setFillColor(fg)
        cgCtx.setStrokeColor(fg)

        // CIContext.render writes top-down (y=0 is top row).
        // After cropping to [minX...maxX, minY...maxY], the three 7x7 finder patterns
        // sit at top-left (0,0), top-right (q-7,0), and bottom-left (0,q-7).
        func isFinder(_ x: Int, _ y: Int) -> Bool {
            (x < 7 && y < 7) || (x >= q - 7 && y < 7) || (x < 7 && y >= q - 7)
        }

        // Draw non-finder modules cleanly (CGContext is bottom-up, so flip Y).
        let overlap: CGFloat = 0.25
        for y in 0..<q {
            for x in 0..<q {
                if isFinder(x, y) { continue }
                let sx = minX + x
                let sy = minY + y
                if pixels[(sy * n + sx) * 4] < 128 {
                    let rect = CGRect(
                        x: CGFloat(x) * m - overlap * 0.5,
                        y: CGFloat(q - 1 - y) * m - overlap * 0.5,
                        width: m + overlap,
                        height: m + overlap
                    )
                    cgCtx.fill(rect)
                }
            }
        }

        // Draw the three 7x7 finder patterns with only the outer-facing corner rounded
        // (the other three corners stay sharp so the QR feels crisp and architectural).
        enum OuterCorner { case topLeft, topRight, bottomLeft }
        func oneCornerPath(_ r: CGRect, corner: OuterCorner, radius: CGFloat) -> CGPath {
            let p = CGMutablePath()
            let tl: CGFloat = corner == .topLeft ? radius : 0
            let tr: CGFloat = corner == .topRight ? radius : 0
            let bl: CGFloat = corner == .bottomLeft ? radius : 0
            p.move(to: CGPoint(x: r.minX + tl, y: r.maxY))
            p.addArc(tangent1End: CGPoint(x: r.maxX, y: r.maxY), tangent2End: CGPoint(x: r.maxX, y: r.minY), radius: tr)
            p.addArc(tangent1End: CGPoint(x: r.maxX, y: r.minY), tangent2End: CGPoint(x: r.minX, y: r.minY), radius: 0)
            p.addArc(tangent1End: CGPoint(x: r.minX, y: r.minY), tangent2End: CGPoint(x: r.minX, y: r.maxY), radius: bl)
            p.addArc(tangent1End: CGPoint(x: r.minX, y: r.maxY), tangent2End: CGPoint(x: r.maxX, y: r.maxY), radius: tl)
            p.closeSubpath()
            return p
        }

        let finders: [(Int, Int, OuterCorner)] = [
            (0, 0, .topLeft),
            (q - 7, 0, .topRight),
            (0, q - 7, .bottomLeft),
        ]
        cgCtx.setLineJoin(.miter)
        for (fx, fy, corner) in finders {
            let bx = CGFloat(fx) * m
            let by = CGFloat(q - fy - 7) * m
            let ringRect = CGRect(x: bx + 0.5 * m, y: by + 0.5 * m, width: 6 * m, height: 6 * m)
            cgCtx.setLineWidth(m)
            cgCtx.addPath(oneCornerPath(ringRect, corner: corner, radius: 2.0 * m))
            cgCtx.strokePath()

            let coreRect = CGRect(x: bx + 2 * m, y: by + 2 * m, width: 3 * m, height: 3 * m)
            cgCtx.addPath(oneCornerPath(coreRect, corner: corner, radius: 1.0 * m))
            cgCtx.fillPath()
        }

        guard let cg = cgCtx.makeImage() else { return nil }
        return NSImage(cgImage: cg, size: NSSize(width: canvasSize, height: canvasSize))
    }

    @MainActor
    static func makeCrispView(image: NSImage? = nil) -> NSView {
        let view = NSView()
        view.wantsLayer = true
        view.translatesAutoresizingMaskIntoConstraints = false
        view.layer?.magnificationFilter = .linear
        view.layer?.minificationFilter = .trilinear
        view.layer?.contentsGravity = .resizeAspect
        setCrispImage(image, on: view)
        return view
    }

    @MainActor
    static func setCrispImage(_ image: NSImage?, on view: NSView) {
        view.layer?.contents = image?.cgImage(forProposedRect: nil, context: nil, hints: nil)
    }
}

@MainActor
private struct QRCodeBadge {
    static let badgeSize: CGFloat = 88

    let view = ThemedView()
    private let qrView = QRCodeImage.makeCrispView()
    private var currentURL: String?

    init() {
        view.pinSize(width: Self.badgeSize, height: Self.badgeSize)
        view.layer?.cornerRadius = 8
        view.layer?.cornerCurve = .continuous
        view.addSubview(qrView)
        qrView.pinCenter(in: view)
        let qrWidth = qrView.widthAnchor.constraint(equalToConstant: Self.badgeSize)
        let qrHeight = qrView.heightAnchor.constraint(equalToConstant: Self.badgeSize)
        NSLayoutConstraint.activate([qrWidth, qrHeight])
        view.onAppearance = { container, dark in
            container.layer?.backgroundColor = dark ? NSColor.white.cgColor : nil
            let size: CGFloat = dark ? (Self.badgeSize - 8) : Self.badgeSize
            qrWidth.constant = size
            qrHeight.constant = size
        }
    }

    mutating func update(url: String?) {
        if let url {
            if url != currentURL {
                currentURL = url
                let image = QRCodeImage.make(from: url)
                QRCodeImage.setCrispImage(image, on: qrView)
                view.isHidden = (image == nil)
            }
        } else {
            currentURL = nil
            QRCodeImage.setCrispImage(nil, on: qrView)
            view.isHidden = true
        }
    }
}

@MainActor
private func configureShareCopyButton(_ button: ModernButton, copied: Bool, lang: AppLanguage) {
    button.variant = copied ? .success : .primary
    button.setStableWidth(
        forTitles: [lang.t("share.copyLink"), lang.t("share.copied")],
        leadingSymbols: ["link", "checkmark"]
    )
    button.configure(
        title: copied ? lang.t("share.copied") : lang.t("share.copyLink"),
        leadingSymbol: copied ? "checkmark" : "link"
    )
}

@MainActor
func configureAICopyButton(_ button: ModernButton, copied: Bool, lang: AppLanguage) {
    button.variant = copied ? .success : .secondary
    button.configure(
        title: copied ? lang.t("ai.copied") : lang.t("ai.copy"),
        leadingSymbol: copied ? "checkmark" : "doc.on.doc"
    )
}

// MARK: - Port Editor Popover

final class PortEditorViewController: NSViewController {
    private let initialPort: UInt16
    private let onApplyPort: (UInt16, @escaping @MainActor (String?) -> Void) -> Void
    private let onDismiss: () -> Void

    private let titleLabel = HubTheme.makeLabel("", size: 12.5, weight: .semibold)
    private let textField = NSTextField()
    private let applyButton = ModernButton(variant: .primary, compact: true)
    private let footnoteLabel = HubTheme.makeLabel("", size: 11, color: .secondaryLabelColor, singleLine: false)
    private var isApplying = false
    private var applyGen: UInt64 = 0

    init(
        initialPort: UInt16,
        onApplyPort: @escaping (UInt16, @escaping @MainActor (String?) -> Void) -> Void,
        onDismiss: @escaping () -> Void
    ) {
        self.initialPort = initialPort
        self.onApplyPort = onApplyPort
        self.onDismiss = onDismiss
        super.init(nibName: nil, bundle: nil)
    }

    required convenience init?(coder: NSCoder) { fatalError() }

    override func loadView() {
        let lang = AppLanguage.shared
        let container = NSView()
        container.translatesAutoresizingMaskIntoConstraints = false

        titleLabel.stringValue = lang.t("direct.portTitle")

        textField.translatesAutoresizingMaskIntoConstraints = false
        textField.bezelStyle = .roundedBezel
        textField.font = NSFont.monospacedSystemFont(ofSize: 12.5, weight: .regular)
        textField.placeholderString = "7444"
        textField.stringValue = String(initialPort)
        textField.target = self
        textField.action = #selector(submitDraftAction(_:))
        (textField.cell as? NSTextFieldCell)?.sendsActionOnEndEditing = false
        textField.pinSize(width: 96)

        applyButton.configure(title: lang.t("direct.portApply"))
        applyButton.onClick = { [weak self] in self?.submitDraft() }

        let inputRow = HubTheme.makeStack([textField, applyButton], orientation: .horizontal, alignment: .centerY, spacing: 8)
        footnoteLabel.stringValue = lang.t("direct.portHint")
        footnoteLabel.preferredMaxLayoutWidth = 196

        let stack = HubTheme.makeStack([titleLabel, inputRow, footnoteLabel], orientation: .vertical, alignment: .leading, spacing: 10)
        container.addSubview(stack)
        container.pinSize(width: 224)
        stack.pinEdges(to: container, inset: 14)

        self.view = container
    }

    override func viewWillDisappear() {
        super.viewWillDisappear()
        applyGen &+= 1
    }

    func setError(_ message: String?) {
        if let message {
            footnoteLabel.stringValue = message
            footnoteLabel.textColor = .systemOrange
        } else {
            footnoteLabel.stringValue = AppLanguage.shared.t("direct.portHint")
            footnoteLabel.textColor = .secondaryLabelColor
        }
    }

    @objc private func submitDraftAction(_ sender: Any?) {
        submitDraft()
    }

    private func submitDraft() {
        guard !isApplying else { return }
        let lang = AppLanguage.shared
        let trimmed = textField.stringValue.trimmingCharacters(in: .whitespacesAndNewlines)
        guard let num = Int(trimmed), (1024...65535).contains(num),
              num != Int(EasyTierAccess.localPort), num != Int(EasyTierAccess.remotePort) else {
            setError(lang.t("direct.portInvalid"))
            return
        }
        isApplying = true
        applyButton.isEnabled = false
        applyGen &+= 1
        let gen = applyGen
        onApplyPort(UInt16(num)) { [weak self] err in
            guard let self else { return }
            self.isApplying = false
            self.applyButton.isEnabled = true
            guard self.applyGen == gen, self.isViewLoaded, self.view.window != nil else { return }
            if let err {
                self.setError(err)
            } else {
                self.setError(nil)
                self.onDismiss()
            }
        }
    }
}

// MARK: - EasyTier Share Card

/// Editable draft of the EasyTier settings shown by `EasyTierShareCard`.
struct EasyTierDraft {
    var mode: EasyTierMode = .manual
    var configServerURL = ""
    var peersText = ""
    var networkName = ""
    /// nil keeps the stored secret untouched.
    var networkSecret: String?
    var virtualIPv4 = ""
    var subnet = EasyTierConfig.defaultSubnet
    var hostname = ""
    var mtuText = ""

    static func peers(from text: String) -> [String] {
        text.split(whereSeparator: { $0 == "\n" || $0 == "," })
            .map { $0.trimmingCharacters(in: .whitespacesAndNewlines) }
            .filter { !$0.isEmpty }
    }

    func applying(to config: inout EasyTierConfig) {
        config.mode = mode
        config.configServerURL = configServerURL
        config.peers = EasyTierDraft.peers(from: peersText)
        config.networkName = networkName
        if let networkSecret { config.networkSecret = networkSecret }
        config.virtualIPv4 = virtualIPv4
        config.subnet = subnet
        config.hostname = hostname
        let mtu = mtuText.trimmingCharacters(in: .whitespacesAndNewlines)
        config.mtu = mtu.isEmpty ? nil : Int(mtu)
    }
}

@MainActor
final class EasyTierShareCard {
    let view = NSView()
    var onCopyLink: (() -> Void)? {
        get { copyButton.onClick }
        set { copyButton.onClick = newValue }
    }
    var onCopyErrorForAI: (() -> Void)? {
        get { aiCopyButton.onClick }
        set { aiCopyButton.onClick = newValue }
    }
    var onToggleEnabled: ((Bool) -> Void)?
    var onApplyDraft: ((EasyTierDraft, @escaping @MainActor (String?) -> Void) -> Void)?

    private let deviceNameLabel = HubTheme.makeLabel("", size: 15, weight: .semibold)
    private let subtitleLabel = HubTheme.makeLabel("", size: 12.5, color: .secondaryLabelColor)
    private let enableSwitch = NSSwitch()
    private let applyButton = ModernButton(variant: .primary, compact: true)
    private let powerButton = ModernButton(variant: .secondary, compact: true)
    private let aiCopyButton = ModernButton(variant: .secondary, compact: true, title: AppLanguage.shared.t("ai.copy"))
    private let copyButton = ModernButton(variant: .primary, compact: false)
    private var qrBadge = QRCodeBadge()

    private let modeControl = NSSegmentedControl()
    private let configServerField = NSTextField()
    private let configServerHint = HubTheme.makeLabel("", size: 11, color: .secondaryLabelColor, singleLine: false)
    private let manualStack = HubTheme.makeStack(orientation: .vertical, alignment: .width, spacing: 8)
    private let peersView = NSTextView()
    private let networkNameField = NSTextField()
    private let networkSecretField = NSSecureTextField()
    private let virtualIPv4Field = NSTextField()
    private let subnetField = NSTextField()
    private let hostnameField = NSTextField()
    private let mtuField = NSTextField()
    private let statusLabel = HubTheme.makeLabel("", size: 11.5, color: .secondaryLabelColor, singleLine: false)
    private let errorLabel = HubTheme.makeLabel("", size: 11.5, color: .systemOrange, singleLine: false)

    private var state = HubViewModel.EasyTierState()
    private var isApplying = false

    init() {
        let iconBadge = IconBadge(
            size: 40,
            cornerRadius: 11,
            symbol: HostController.localDeviceType == "desktop" ? "desktopcomputer" : "laptopcomputer",
            symbolSize: 18,
            symbolWeight: .medium,
            tone: .accent
        )
        view.translatesAutoresizingMaskIntoConstraints = false
        deviceNameLabel.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        subtitleLabel.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)

        let titleStack = HubTheme.makeStack([deviceNameLabel, subtitleLabel], orientation: .vertical, alignment: .leading, spacing: 2)
        enableSwitch.controlSize = .small
        enableSwitch.translatesAutoresizingMaskIntoConstraints = false
        enableSwitch.target = self
        enableSwitch.action = #selector(switchToggled(_:))
        let headerRow = HubTheme.makeStack(
            [iconBadge.view, titleStack, HubTheme.makeSpacer(minWidth: 8), enableSwitch],
            orientation: .horizontal, alignment: .centerY, spacing: 12
        )

        modeControl.segmentCount = 2
        modeControl.trackingMode = .selectOne
        modeControl.selectedSegment = 0
        modeControl.translatesAutoresizingMaskIntoConstraints = false
        modeControl.target = self
        modeControl.action = #selector(modeChanged(_:))
        modeControl.widthAnchor.constraint(equalToConstant: 280).isActive = true

        for field in [configServerField, networkNameField, networkSecretField, virtualIPv4Field, subnetField, hostnameField, mtuField] {
            field.translatesAutoresizingMaskIntoConstraints = false
            field.bezelStyle = .roundedBezel
            field.font = NSFont.monospacedSystemFont(ofSize: 12, weight: .regular)
            field.lineBreakMode = .byTruncatingTail
            field.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        }
        configServerField.placeholderString = "udp://10.0.0.5:22020/<token>"
        configServerHint.stringValue = ""
        configServerHint.preferredMaxLayoutWidth = 380

        let peersScroll = NSScrollView()
        peersScroll.translatesAutoresizingMaskIntoConstraints = false
        peersScroll.hasVerticalScroller = true
        peersScroll.borderType = .bezelBorder
        peersScroll.drawsBackground = true
        peersView.minSize = NSSize(width: 0, height: 52)
        peersView.maxSize = NSSize(width: CGFloat.greatestFiniteMagnitude, height: CGFloat.greatestFiniteMagnitude)
        peersView.isVerticallyResizable = true
        peersView.isHorizontallyResizable = false
        peersView.autoresizingMask = [.width]
        peersView.font = NSFont.monospacedSystemFont(ofSize: 12, weight: .regular)
        peersView.allowsUndo = true
        peersView.textContainerInset = NSSize(width: 4, height: 4)
        peersScroll.documentView = peersView
        peersScroll.heightAnchor.constraint(greaterThanOrEqualToConstant: 58).isActive = true

        applyButton.onClick = { [weak self] in self?.submitDraft() }
        powerButton.onClick = { [weak self] in
            guard let self else { return }
            self.onToggleEnabled?(!self.state.enabled)
        }
        aiCopyButton.isHidden = true
        copyButton.onClick = { [weak self] in self?.onCopyLink?() }

        let modeRow = HubTheme.makeStack([modeControl], orientation: .horizontal, alignment: .centerY, spacing: 8)

        let configStack = HubTheme.makeStack(
            [configServerField, configServerHint],
            orientation: .vertical, alignment: .width, spacing: 4
        )

        let fieldRows: [NSView] = [
            labeledRow(AppLanguage.shared.t("easytier.networkName"), networkNameField),
            labeledRow(AppLanguage.shared.t("easytier.networkSecret"), networkSecretField),
            HubTheme.makeStack(
                [
                    labeledRow(AppLanguage.shared.t("easytier.virtualIPv4"), virtualIPv4Field),
                    labeledRow(AppLanguage.shared.t("easytier.subnet"), subnetField)
                ],
                orientation: .horizontal, alignment: .centerY, spacing: 10
            ),
            HubTheme.makeStack(
                [
                    labeledRow(AppLanguage.shared.t("easytier.hostname"), hostnameField),
                    labeledRow(AppLanguage.shared.t("easytier.mtu"), mtuField)
                ],
                orientation: .horizontal, alignment: .centerY, spacing: 10
            )
        ]
        for row in fieldRows { manualStack.addArrangedSubview(row) }
        manualStack.addArrangedSubview(HubTheme.makeStack(
            [labeledRow(AppLanguage.shared.t("easytier.nodes"), peersScroll, fill: true)],
            orientation: .vertical, alignment: .width, spacing: 4
        ))

        let formStack = HubTheme.makeStack(orientation: .vertical, alignment: .width, spacing: 10)
        formStack.addArrangedSubview(modeRow)
        formStack.addArrangedSubview(configStack)
        formStack.addArrangedSubview(manualStack)
        formStack.addArrangedSubview(HubTheme.makeStack(
            [applyButton, powerButton, HubTheme.makeSpacer(minWidth: 8), copyButton],
            orientation: .horizontal, alignment: .centerY, spacing: 8
        ))
        formStack.addArrangedSubview(statusLabel)
        formStack.addArrangedSubview(errorLabel)

        let leftStack = HubTheme.makeStack([headerRow, formStack], orientation: .vertical, alignment: .width, spacing: 12)
        let bodyRow = HubTheme.makeStack(
            [leftStack, HubTheme.makeSpacer(minWidth: 8, priority: .init(1)), qrBadge.view],
            orientation: .horizontal, alignment: .centerY, spacing: 14
        )
        let aiRow = HubTheme.makeStack([aiCopyButton, HubTheme.makeSpacer(priority: .init(1))], orientation: .horizontal, alignment: .centerY, spacing: 8)

        let rootStack = HubTheme.makeStack([bodyRow, aiRow], orientation: .vertical, alignment: .width, spacing: 10)
        view.addSubview(rootStack)
        rootStack.pinEdges(to: view)
    }

    private func labeledRow(_ label: String, _ control: NSView, fill: Bool = false) -> NSView {
        let titleLabel = HubTheme.makeLabel(label, size: 11, weight: .medium, color: .secondaryLabelColor)
        titleLabel.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        if fill {
            let stack = HubTheme.makeStack([titleLabel, control], orientation: .vertical, alignment: .width, spacing: 3)
            return stack
        }
        control.setContentHuggingPriority(.defaultLow, for: .horizontal)
        return HubTheme.makeStack([titleLabel, control], orientation: .vertical, alignment: .width, spacing: 3)
    }

    func update(state: HubState, lang: AppLanguage) {
        let easyTier = state.easyTier
        let settingsChanged = easyTier != self.state
        self.state = easyTier

        deviceNameLabel.stringValue = state.deviceName
        subtitleLabel.stringValue = easyTier.running
            ? lang.t("share.scanOrCopy")
            : (easyTier.enabled ? lang.t("easytier.connecting") : lang.t("easytier.disabled"))
        subtitleLabel.textColor = easyTier.running ? .secondaryLabelColor : .systemOrange

        enableSwitch.state = easyTier.enabled ? .on : .off

        if settingsChanged {
            syncFields(from: easyTier, lang: lang)
        }
        configureModeLabels(lang: lang)
        configServerHint.stringValue = easyTier.mode == .configServer
            ? lang.t("easytier.configServerHint")
            : ""
        errorLabel.stringValue = easyTier.error ?? ""
        errorLabel.isHidden = (easyTier.error == nil)
        statusLabel.stringValue = statusText(state: easyTier, lang: lang)

        applyButton.configure(title: lang.t("easytier.apply"), leadingSymbol: "checkmark")
        applyButton.isEnabled = !isApplying
        powerButton.configure(
            title: easyTier.enabled ? lang.t("easytier.stopAction") : lang.t("easytier.startAction"),
            leadingSymbol: easyTier.enabled ? "stop.circle" : "play.circle"
        )
        copyButton.isHidden = easyTier.shareURL == nil
        if easyTier.shareURL != nil {
            configureShareCopyButton(copyButton, copied: state.copied, lang: lang)
        }
        let showAI = easyTier.error != nil
        aiCopyButton.isHidden = !showAI
        if showAI {
            configureAICopyButton(aiCopyButton, copied: state.aiCopiedTarget == .easytier, lang: lang)
        }
        qrBadge.update(url: easyTier.qrURL)
    }

    private func statusText(state easyTier: HubViewModel.EasyTierState, lang: AppLanguage) -> String {
        guard easyTier.enabled else { return lang.t("easytier.startAction") }
        var parts: [String] = []
        parts.append(lang.t("easytier.mode." + easyTier.mode.rawValue))
        if easyTier.mode == .configServer {
            parts.append(EasyTierConfig.configServerEndpoint(easyTier.configServerURL))
        } else {
            parts.append(EasyTierConfig.masked(easyTier.networkName))
        }
        if let address = easyTier.addresses.first {
            parts.append("\(lang.t("easytier.virtualIPv4")) \(address)")
        }
        parts.append("\(easyTier.peerCount) " + lang.t("easytier.peersCount"))
        return parts.joined(separator: " · ")
    }

    private func configureModeLabels(lang: AppLanguage) {
        modeControl.setLabel(lang.t("easytier.mode.configServer"), forSegment: 0)
        modeControl.setLabel(lang.t("easytier.mode.manual"), forSegment: 1)
    }

    /// True while the given control holds the window's keyboard focus.
    private func isEditing(_ control: NSView) -> Bool {
        control.window?.firstResponder === control
    }

    /// Field edits are never clobbered while the operator is typing.
    private func syncFields(from easyTier: HubViewModel.EasyTierState, lang: AppLanguage) {
        let derived = easyTier.derivedVirtualIPv4
        if !isEditing(configServerField) {
            configServerField.stringValue = easyTier.configServerURL
        }
        if !isEditing(peersView) {
            peersView.string = easyTier.peers.joined(separator: "\n")
        }
        if !isEditing(networkNameField) {
            networkNameField.stringValue = easyTier.networkName
        }
        if !isEditing(networkSecretField) {
            networkSecretField.stringValue = ""
            networkSecretField.placeholderString = easyTier.hasNetworkSecret
                ? String(repeating: "•", count: 8)
                : lang.t("easytier.networkSecretPlaceholder")
        }
        if !isEditing(virtualIPv4Field) {
            virtualIPv4Field.stringValue = easyTier.virtualIPv4
            virtualIPv4Field.placeholderString = derived.isEmpty ? lang.t("easytier.auto") : derived
        }
        if !isEditing(subnetField) {
            subnetField.stringValue = easyTier.subnet
        }
        if !isEditing(hostnameField) {
            hostnameField.stringValue = easyTier.hostname
        }
        if !isEditing(hostnameField) {
            hostnameField.placeholderString = lang.t("easytier.deviceNameDefault")
        }
        if !isEditing(mtuField) {
            mtuField.stringValue = easyTier.mtuText
        }
        modeControl.selectedSegment = easyTier.mode == .configServer ? 0 : 1
        configServerField.isHidden = easyTier.mode != .configServer
        configServerHint.isHidden = easyTier.mode != .configServer
        manualStack.isHidden = easyTier.mode != .manual
    }

    private func currentDraft() -> EasyTierDraft {
        var draft = EasyTierDraft()
        draft.mode = modeControl.selectedSegment == 0 ? .configServer : .manual
        draft.configServerURL = configServerField.stringValue
        draft.peersText = peersView.string
        draft.networkName = networkNameField.stringValue
        let secret = networkSecretField.stringValue.trimmingCharacters(in: .whitespacesAndNewlines)
        draft.networkSecret = secret.isEmpty ? nil : secret
        draft.virtualIPv4 = virtualIPv4Field.stringValue
        draft.subnet = subnetField.stringValue
        draft.hostname = hostnameField.stringValue
        draft.mtuText = mtuField.stringValue
        return draft
    }

    private func submitDraft() {
        guard !isApplying else { return }
        isApplying = true
        applyButton.isEnabled = false
        let draft = currentDraft()
        onApplyDraft?(draft) { [weak self] error in
            guard let self else { return }
            self.isApplying = false
            self.applyButton.isEnabled = true
            if error == nil {
                self.networkSecretField.stringValue = ""
            }
            self.state.error = error
        }
    }

    @objc private func switchToggled(_ sender: NSSwitch) {
        onToggleEnabled?(sender.state == .on)
    }

    @objc private func modeChanged(_ sender: NSSegmentedControl) {
        let mode: EasyTierMode = sender.selectedSegment == 0 ? .configServer : .manual
        configServerField.isHidden = mode != .configServer
        configServerHint.isHidden = mode != .configServer
        manualStack.isHidden = mode != .manual
        configServerHint.stringValue = mode == .configServer
            ? AppLanguage.shared.t("easytier.configServerHint")
            : ""
    }
}

// MARK: - Direct Share Card

@MainActor
final class DirectShareCard: NSObject {
    let view = NSView()
    var onToggleEnabled: ((Bool) -> Void)?
    var onSelectAddress: ((String) -> Void)?
    var onCopyLink: (() -> Void)?
    var onRotateToken: (() -> Void)?
    var onSetPort: ((UInt16, @escaping @MainActor (String?) -> Void) -> Void)?
    var onCopyErrorForAI: (() -> Void)? {
        get { aiCopyButton.onClick }
        set { aiCopyButton.onClick = newValue }
    }

    private let iconBadge = IconBadge(
        size: 40,
        cornerRadius: 11,
        symbol: "network",
        symbolSize: 18,
        symbolWeight: .medium,
        tone: .accent
    )
    private let titleLabel = HubTheme.makeLabel("", size: 15, weight: .semibold)
    let portPill = HubActionControl()
    private let portLabel = HubTheme.makeLabel("", size: 11, weight: .medium, monospaced: true, color: .secondaryLabelColor)
    private let subtitleLabel = HubTheme.makeLabel("", size: 12.5, color: .secondaryLabelColor)
    private let enableSwitch = NSSwitch()

    private let expandedStack = HubTheme.makeStack(orientation: .vertical, alignment: .width, spacing: 16)
    private let noInterfaceLabel = HubTheme.makeLabel("", size: 12, color: .secondaryLabelColor)
    private let interfacePicker = HubActionControl()
    private let interfaceLabel = HubTheme.makeLabel("", size: 12.5, weight: .medium, monospaced: true)
    private let interfaceChevron = HubTheme.makeSymbolView("chevron.up.down", size: 10, weight: .semibold, tint: .secondaryLabelColor)
    private let copyButton = ModernButton(variant: .primary, compact: false)
    private let rotateButton = ModernButton(variant: .icon, compact: false, leadingSymbol: "arrow.clockwise")
    private let aiCopyButton = ModernButton(variant: .secondary, compact: true, title: AppLanguage.shared.t("ai.copy"))
    private let aiRow = HubTheme.makeStack(orientation: .horizontal, alignment: .centerY, spacing: 8)
    private var qrBadge = QRCodeBadge()

    private var currentInterfaces: [DirectNetworkInterface] = []
    private var selectedInterfaceAddress: String?
    private var currentPort: UInt16 = DirectNetworkConfig.defaultPort
    private var portPopover: NSPopover?

    override init() {
        super.init()
        view.translatesAutoresizingMaskIntoConstraints = false

        portPill.wantsLayer = true
        portPill.translatesAutoresizingMaskIntoConstraints = false
        portPill.isPill = true
        portPill.tracksHover = true
        portPill.customAccessibilityLabel = AppLanguage.shared.t("direct.portTitle")
        portLabel.setContentCompressionResistancePriority(.required, for: .horizontal)
        portPill.addSubview(portLabel)
        portLabel.pinEdges(to: portPill, horizontal: 7, vertical: 2)
        portPill.hoverLabel = portLabel
        portPill.hoverFill = (.labelColor, 0.06, 0.11)
        portPill.onClick = { [weak self] in self?.togglePortPopover() }

        let titleRow = HubTheme.makeStack([titleLabel, portPill], orientation: .horizontal, alignment: .centerY, spacing: 6)
        subtitleLabel.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)

        let headerTextStack = HubTheme.makeStack([titleRow, subtitleLabel], orientation: .vertical, alignment: .leading, spacing: 2)

        enableSwitch.controlSize = .small
        enableSwitch.translatesAutoresizingMaskIntoConstraints = false
        enableSwitch.target = self
        enableSwitch.action = #selector(switchToggled(_:))

        let topRow = HubTheme.makeStack([iconBadge.view, headerTextStack, HubTheme.makeSpacer(minWidth: 8), enableSwitch], orientation: .horizontal, alignment: .centerY, spacing: 12)

        interfacePicker.wantsLayer = true
        interfacePicker.translatesAutoresizingMaskIntoConstraints = false
        interfacePicker.tracksHover = true
        interfacePicker.customAccessibilityRole = .popUpButton
        interfacePicker.layer?.cornerRadius = 8
        interfacePicker.layer?.cornerCurve = .continuous
        interfacePicker.layer?.borderWidth = 1
        interfacePicker.focusRingCornerRadius = 8
        interfaceLabel.font = NSFont.monospacedDigitSystemFont(ofSize: 12.5, weight: .medium)
        interfaceLabel.setContentCompressionResistancePriority(.defaultLow, for: .horizontal)
        interfaceChevron.setContentHuggingPriority(.required, for: .horizontal)
        let pickerStack = HubTheme.makeStack(
            [interfaceLabel, HubTheme.makeSpacer(minWidth: 8, priority: .init(1)), interfaceChevron],
            orientation: .horizontal,
            alignment: .centerY,
            spacing: 6
        )
        interfacePicker.addSubview(pickerStack)
        pickerStack.pinEdges(to: interfacePicker, horizontal: 10, vertical: 0)
        interfacePicker.heightAnchor.constraint(equalToConstant: 34).isActive = true
        interfacePicker.widthAnchor.constraint(lessThanOrEqualToConstant: 230).isActive = true
        interfacePicker.onAppearance = { ctrl, dark, hovering in
            guard let layer = ctrl.layer else { return }
            if dark {
                layer.backgroundColor = NSColor.white.withAlphaComponent(hovering ? 0.11 : 0.07).cgColor
                layer.borderColor = NSColor.white.withAlphaComponent(hovering ? 0.22 : 0.14).cgColor
            } else {
                let base = NSColor.controlBackgroundColor
                let bg = hovering ? (base.blended(withFraction: 0.05, of: .labelColor) ?? base) : base
                layer.backgroundColor = bg.cgColor
                layer.borderColor = NSColor.labelColor.withAlphaComponent(hovering ? 0.18 : 0.11).cgColor
            }
            layer.shadowColor = NSColor.black.withAlphaComponent(0.04).cgColor
            layer.shadowRadius = 2
            layer.shadowOffset = CGSize(width: 0, height: -1)
            layer.shadowOpacity = 1
        }
        interfacePicker.onClick = { [weak self] in self?.showInterfaceMenu() }

        copyButton.onClick = { [weak self] in self?.onCopyLink?() }
        copyButton.setContentHuggingPriority(.defaultLow, for: .horizontal)
        rotateButton.customAccessibilityLabel = AppLanguage.shared.t("direct.rotateHelp")
        rotateButton.setContentHuggingPriority(.required, for: .horizontal)
        rotateButton.onClick = { [weak self] in self?.onRotateToken?() }

        let buttonRow = HubTheme.makeStack([copyButton, rotateButton], orientation: .horizontal, alignment: .centerY, spacing: 8)
        let leftControls = HubTheme.makeStack([noInterfaceLabel, interfacePicker, buttonRow], orientation: .vertical, alignment: .width, spacing: 12)
        leftControls.setContentHuggingPriority(.defaultHigh, for: .horizontal)
        let bodyRow = HubTheme.makeStack([leftControls, HubTheme.makeSpacer(minWidth: 8, priority: .init(1)), qrBadge.view], orientation: .horizontal, alignment: .centerY, spacing: 14)

        expandedStack.addArrangedSubview(HubTheme.makeDivider(alpha: 0.45))
        expandedStack.addArrangedSubview(bodyRow)

        aiRow.addArrangedSubview(aiCopyButton)
        aiRow.addArrangedSubview(HubTheme.makeSpacer(priority: .init(1)))
        aiRow.isHidden = true

        let rootStack = HubTheme.makeStack([topRow, aiRow, expandedStack], orientation: .vertical, alignment: .width, spacing: 12)
        view.addSubview(rootStack)
        rootStack.pinEdges(to: view)
    }

    func update(state: HubState, lang: AppLanguage) {
        titleLabel.stringValue = lang.t("direct.title")
        currentPort = state.directPort
        portLabel.stringValue = ":\(state.directPort)"
        portPill.customAccessibilityLabel = "\(lang.t("direct.portTitle")) :\(state.directPort)"
        portPill.toolTip = lang.t("direct.portTooltip")
        iconBadge.configure(symbol: "network", tone: state.directEnabled ? .accent : .muted)

        if state.directError != nil {
            subtitleLabel.stringValue = lang.t("ai.directFailed")
            subtitleLabel.textColor = .systemOrange
            aiRow.isHidden = false
            configureAICopyButton(aiCopyButton, copied: state.aiCopiedTarget == .direct, lang: lang)
        } else {
            aiRow.isHidden = true
            if state.directEnabled {
                subtitleLabel.stringValue = lang.t("direct.active")
                subtitleLabel.textColor = .secondaryLabelColor
            } else {
                subtitleLabel.stringValue = lang.t("direct.inactive")
                subtitleLabel.textColor = .secondaryLabelColor
            }
        }

        enableSwitch.state = state.directEnabled ? .on : .off
        expandedStack.isHidden = !state.directEnabled

        if !state.directEnabled {
            return
        }

        currentInterfaces = state.directInterfaces
        if state.directInterfaces.isEmpty {
            noInterfaceLabel.stringValue = lang.t("direct.noInterface")
            noInterfaceLabel.isHidden = false
            interfacePicker.isHidden = true
            selectedInterfaceAddress = nil
        } else {
            noInterfaceLabel.isHidden = true
            interfacePicker.isHidden = false
            let selected = state.directInterfaces.first(where: { $0.address == state.selectedDirectAddress })
                ?? state.directInterfaces[0]
            selectedInterfaceAddress = selected.address
            interfaceLabel.stringValue = selected.label
            interfacePicker.customAccessibilityLabel = selected.label
            interfaceChevron.isHidden = state.directInterfaces.count <= 1
        }

        let shareURL = state.directShareURL
        configureShareCopyButton(copyButton, copied: state.directCopied, lang: lang)
        copyButton.isEnabled = (shareURL != nil)
        let rotateHelp = lang.t("direct.rotateHelp")
        rotateButton.toolTip = rotateHelp
        rotateButton.customAccessibilityLabel = rotateHelp
        qrBadge.update(url: state.directQRURL)
    }

    @objc private func switchToggled(_ sender: NSSwitch) {
        onToggleEnabled?(sender.state == .on)
    }

    private func showInterfaceMenu() {
        guard !currentInterfaces.isEmpty else { return }
        let menu = NSMenu()
        for iface in currentInterfaces {
            let item = NSMenuItem(title: iface.label, action: #selector(interfaceSelected(_:)), keyEquivalent: "")
            item.target = self
            item.representedObject = iface.address
            item.state = (iface.address == selectedInterfaceAddress) ? .on : .off
            menu.addItem(item)
        }
        menu.popUp(positioning: nil, at: NSPoint(x: 0, y: interfacePicker.bounds.maxY + 4), in: interfacePicker)
    }

    @objc private func interfaceSelected(_ sender: NSMenuItem) {
        guard let address = sender.representedObject as? String else { return }
        onSelectAddress?(address)
    }

    func togglePortPopover() {
        if let popover = portPopover, popover.isShown {
            popover.close()
            return
        }
        let popover = NSPopover()
        popover.behavior = .transient
        popover.contentViewController = PortEditorViewController(
            initialPort: currentPort,
            onApplyPort: { [weak self] port, done in
                guard let self, let handler = self.onSetPort else { done(nil); return }
                handler(port, done)
            },
            onDismiss: { [weak popover] in popover?.close() }
        )
        popover.show(relativeTo: portPill.bounds, of: portPill, preferredEdge: .maxY)
        portPopover = popover
    }

    func closePortPopover() {
        portPopover?.close()
    }
}
