// Draws the app icon: "ETM" in the launcher's green on black, 1024x1024.
// Usage: swift make_icon.swift <out.png>
import AppKit
import CoreGraphics
import CoreText

let args = CommandLine.arguments
guard args.count == 2 else {
    FileHandle.standardError.write("usage: make_icon.swift <out.png>\n".data(using: .utf8)!)
    exit(2)
}
let size = 1024
let space = CGColorSpace(name: CGColorSpace.sRGB)!
let ctx = CGContext(data: nil, width: size, height: size, bitsPerComponent: 8, bytesPerRow: 0, space: space,
                    bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)!
ctx.setFillColor(CGColor(srgbRed: 0, green: 0, blue: 0, alpha: 1))
ctx.fill(CGRect(x: 0, y: 0, width: size, height: size))

let fontPath = NSHomeDirectory() + "/Library/Fonts/BarlowSemiCondensed-SemiBold.ttf"
guard let provider = CGDataProvider(filename: fontPath), let cgFont = CGFont(provider) else {
    FileHandle.standardError.write("missing font \(fontPath)\n".data(using: .utf8)!)
    exit(1)
}
let font = CTFontCreateWithGraphicsFont(cgFont, 420, nil, nil)
let green = CGColor(srgbRed: 0x46 / 255.0, green: 0xF0 / 255.0, blue: 0x78 / 255.0, alpha: 1)
let text = NSAttributedString(string: "ETM", attributes: [
    NSAttributedString.Key(kCTFontAttributeName as String): font,
    NSAttributedString.Key(kCTForegroundColorAttributeName as String): green,
])
let line = CTLineCreateWithAttributedString(text)
let bounds = CTLineGetBoundsWithOptions(line, .useGlyphPathBounds)
ctx.textPosition = CGPoint(x: (CGFloat(size) - bounds.width) / 2 - bounds.minX,
                           y: (CGFloat(size) - bounds.height) / 2 - bounds.minY)
CTLineDraw(line, ctx)

let image = ctx.makeImage()!
let rep = NSBitmapImageRep(cgImage: image)
try! rep.representation(using: .png, properties: [:])!.write(to: URL(fileURLWithPath: args[1]))
