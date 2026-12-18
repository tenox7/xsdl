// SPDX-License-Identifier: MIT OR X11
//
// Xsdl - draw the icon of the macOS application.
// Usage: swift gen_icon.swift OUTPUT_DIR
// The result is OUTPUT_DIR/AppIcon.icns: a dark screen with an X.
import AppKit

let outDir = CommandLine.arguments.count > 1 ? CommandLine.arguments[1] : "build"
let iconsetPath = "\(outDir)/AppIcon.iconset"
try FileManager.default.createDirectory(atPath: iconsetPath, withIntermediateDirectories: true)

let entries: [(String, Int)] = [
    ("icon_16x16", 16), ("icon_16x16@2x", 32),
    ("icon_32x32", 32), ("icon_32x32@2x", 64),
    ("icon_128x128", 128), ("icon_128x128@2x", 256),
    ("icon_256x256", 256), ("icon_256x256@2x", 512),
    ("icon_512x512", 512), ("icon_512x512@2x", 1024),
]

/// One stroke of the X: a parallelogram from the top to the bottom.
/// `top` and `bottom` are the left ends of its two horizontal edges.
func stroke(_ box: NSRect, top: CGFloat, bottom: CGFloat, width: CGFloat) -> NSBezierPath {
    let p = NSBezierPath()
    p.move(to: NSPoint(x: box.minX + top * box.width, y: box.maxY))
    p.line(to: NSPoint(x: box.minX + (top + width) * box.width, y: box.maxY))
    p.line(to: NSPoint(x: box.minX + (bottom + width) * box.width, y: box.minY))
    p.line(to: NSPoint(x: box.minX + bottom * box.width, y: box.minY))
    p.close()
    return p
}

for (name, px) in entries {
    let s = CGFloat(px)
    let rep = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: px, pixelsHigh: px,
                               bitsPerSample: 8, samplesPerPixel: 4, hasAlpha: true,
                               isPlanar: false, colorSpaceName: .deviceRGB,
                               bytesPerRow: 0, bitsPerPixel: 0)!
    NSGraphicsContext.saveGraphicsState()
    NSGraphicsContext.current = NSGraphicsContext(bitmapImageRep: rep)

    // the screen
    let inset = s * 0.10
    let rect = NSRect(x: inset, y: inset, width: s - inset * 2, height: s - inset * 2)
    let r = s * 0.22
    let bg = NSBezierPath(roundedRect: rect, xRadius: r, yRadius: r)
    NSGradient(
        starting: NSColor(red: 0.16, green: 0.20, blue: 0.27, alpha: 1),
        ending: NSColor(red: 0.05, green: 0.07, blue: 0.10, alpha: 1)
    )?.draw(in: bg, angle: -90)

    // the X: a thick stroke and a thin stroke, as in the logo of X
    let side = rect.width * 0.56
    let box = NSRect(x: rect.midX - side / 2, y: rect.midY - side / 2, width: side, height: side)
    let thick = stroke(box, top: 0.0, bottom: 0.72, width: 0.28)
    let thin = stroke(box, top: 0.90, bottom: 0.0, width: 0.10)
    NSColor(red: 0.20, green: 0.82, blue: 0.72, alpha: 1).setFill()
    thin.fill()
    // a dark gap around the thick stroke, so that it is in front
    NSColor(red: 0.09, green: 0.12, blue: 0.17, alpha: 1).setStroke()
    thick.lineWidth = s * 0.035
    thick.stroke()
    NSColor.white.setFill()
    thick.fill()

    NSGraphicsContext.restoreGraphicsState()
    guard let png = rep.representation(using: .png, properties: [:]) else { continue }
    try png.write(to: URL(fileURLWithPath: "\(iconsetPath)/\(name).png"))
}

let icnsPath = "\(outDir)/AppIcon.icns"
let task = Process()
task.executableURL = URL(fileURLWithPath: "/usr/bin/iconutil")
task.arguments = ["-c", "icns", "-o", icnsPath, iconsetPath]
try task.run()
task.waitUntilExit()
guard task.terminationStatus == 0 else { fatalError("iconutil failed") }
try FileManager.default.removeItem(atPath: iconsetPath)
print("Created \(icnsPath)")
