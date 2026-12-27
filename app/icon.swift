// Turns icon.svg into the sizes of an .iconset: swift icon.swift icon.svg out.iconset
import AppKit

let words = CommandLine.arguments
let drawing = NSImage(contentsOfFile: words[1])!
for points in [16, 32, 128, 256, 512] {
  for scale in [1, 2] {
    let side = points * scale
    let image = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: side, pixelsHigh: side, bitsPerSample: 8, samplesPerPixel: 4,
                                 hasAlpha: true, isPlanar: false, colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0)!
    NSGraphicsContext.current = NSGraphicsContext(bitmapImageRep: image)
    drawing.draw(in: NSRect(x: 0, y: 0, width: side, height: side))
    let name = "icon_\(points)x\(points)\(scale == 2 ? "@2x" : "").png"
    try image.representation(using: .png, properties: [:])!.write(to: URL(filePath: words[2]).appending(path: name))
  }
}
