import Cocoa

/// Draws a monochromatic template menu-bar icon depicting a display with a USB symbol inside.
enum MenuBarIcon {
    static func makeTemplateImage() -> NSImage {
        let size = NSSize(width: 22, height: 18)
        let image = NSImage(size: size, flipped: false) { _ in
            NSColor.black.setStroke()
            NSColor.black.setFill()

            // Monitor stand base
            let base = NSBezierPath()
            base.lineWidth = 1.4
            base.lineCapStyle = .round
            base.move(to: NSPoint(x: 7.0, y: 1.5))
            base.line(to: NSPoint(x: 15.0, y: 1.5))
            base.stroke()

            // Monitor stand neck
            let neck = NSBezierPath()
            neck.lineWidth = 1.6
            neck.move(to: NSPoint(x: 11.0, y: 1.5))
            neck.line(to: NSPoint(x: 11.0, y: 4.0))
            neck.stroke()

            // Monitor bezel
            let bezel = NSBezierPath(
                roundedRect: NSRect(x: 1.5, y: 4.0, width: 19.0, height: 12.5),
                xRadius: 2.2,
                yRadius: 2.2
            )
            bezel.lineWidth = 1.4
            bezel.stroke()

            // USB trident (horizontal, centered at y = 10.25)
            let startDot = NSBezierPath(
                ovalIn: NSRect(x: 5.6 - 1.35, y: 10.25 - 1.35, width: 2.7, height: 2.7)
            )
            startDot.fill()

            let shaft = NSBezierPath()
            shaft.lineWidth = 1.15
            shaft.lineCapStyle = .round
            shaft.move(to: NSPoint(x: 6.8, y: 10.25))
            shaft.line(to: NSPoint(x: 15.2, y: 10.25))
            shaft.stroke()

            let arrow = NSBezierPath()
            arrow.move(to: NSPoint(x: 17.3, y: 10.25))
            arrow.line(to: NSPoint(x: 14.9, y: 11.75))
            arrow.line(to: NSPoint(x: 14.9, y: 8.75))
            arrow.close()
            arrow.fill()

            // Upper branch + circle terminal
            let upper = NSBezierPath()
            upper.lineWidth = 1.0
            upper.lineCapStyle = .round
            upper.lineJoinStyle = .round
            upper.move(to: NSPoint(x: 8.4, y: 10.25))
            upper.line(to: NSPoint(x: 10.2, y: 13.0))
            upper.line(to: NSPoint(x: 12.6, y: 13.0))
            upper.stroke()

            let upperDot = NSBezierPath(
                ovalIn: NSRect(x: 13.2 - 1.05, y: 13.0 - 1.05, width: 2.1, height: 2.1)
            )
            upperDot.fill()

            // Lower branch + square terminal
            let lower = NSBezierPath()
            lower.lineWidth = 1.0
            lower.lineCapStyle = .round
            lower.lineJoinStyle = .round
            lower.move(to: NSPoint(x: 9.6, y: 10.25))
            lower.line(to: NSPoint(x: 11.3, y: 7.5))
            lower.line(to: NSPoint(x: 13.2, y: 7.5))
            lower.stroke()

            let lowerSquare = NSBezierPath(rect: NSRect(x: 12.85, y: 6.55, width: 1.9, height: 1.9))
            lowerSquare.fill()

            return true
        }
        image.isTemplate = true
        image.accessibilityDescription = "DL-165 Display"
        return image
    }
}
