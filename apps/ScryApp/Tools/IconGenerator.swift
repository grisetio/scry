import CoreGraphics
import Foundation
import ImageIO

@main
struct IconGenerator {
    static func render(_ pixels: Int) throws -> CGImage {
        let space = CGColorSpace(name: CGColorSpace.sRGB)!
        func canvas(_ size: Int) throws -> CGContext {
            guard let context = CGContext(data: nil, width: size, height: size, bitsPerComponent: 8,
                                          bytesPerRow: 0, space: space,
                                          bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue) else {
                throw CocoaError(.coderInvalidValue)
            }
            return context
        }

        let size = max(pixels, 256)
        let context = try canvas(size)
        context.scaleBy(x: CGFloat(size) / 1024, y: CGFloat(size) / 1024)
        let tile = CGMutablePath()
        tile.move(to: CGPoint(x: 512, y: 920))
        for quadrant in 0..<4 {
            let rotate = CGAffineTransform(translationX: 512, y: 512)
                .rotated(by: -.pi * CGFloat(quadrant) / 2)
            tile.addLine(to: CGPoint(x: 110, y: 408).applying(rotate))
            tile.addCurve(to: CGPoint(x: 408, y: 110).applying(rotate),
                          control1: CGPoint(x: 332, y: 408).applying(rotate),
                          control2: CGPoint(x: 408, y: 332).applying(rotate))
        }
        tile.closeSubpath()
        context.saveGState()
        context.setShadow(offset: CGSize(width: 0, height: -19), blur: 32, color: CGColor(gray: 0, alpha: 0.26))
        context.addPath(tile)
        context.fillPath()
        context.restoreGState()
        context.addPath(tile)
        context.clip()
        let field = CGGradient(colorSpace: space, colorComponents: [
            0.08, 0.54, 0.66, 1, 0.035, 0.28, 0.46, 1, 0.035, 0.12, 0.24, 1
        ], locations: [0, 0.56, 1], count: 3)!
        context.drawLinearGradient(field, start: CGPoint(x: 300, y: 940), end: CGPoint(x: 710, y: 84),
                                   options: [.drawsBeforeStartLocation, .drawsAfterEndLocation])
        context.setStrokeColor(gray: 1, alpha: 0.24)
        context.setLineWidth(10)
        context.addPath(tile)
        context.strokePath()

        let small = pixels <= 32
        let eye = CGMutablePath()
        eye.move(to: CGPoint(x: 196, y: 512))
        eye.addCurve(to: CGPoint(x: 828, y: 512),
                     control1: CGPoint(x: 368, y: 790), control2: CGPoint(x: 656, y: 790))
        eye.addCurve(to: CGPoint(x: 196, y: 512),
                     control1: CGPoint(x: 656, y: 234), control2: CGPoint(x: 368, y: 234))
        eye.closeSubpath()
        context.setLineJoin(.round)
        context.setLineWidth(small ? 72 : 54)
        context.setStrokeColor(gray: 1, alpha: 1)
        context.addPath(eye)
        context.strokePath()

        context.setFillColor(red: 0.53, green: 0.96, blue: 0.95, alpha: 1)
        context.fillEllipse(in: CGRect(x: 400, y: 400, width: 224, height: 224))
        if !small {
            context.setFillColor(gray: 1, alpha: 1)
            context.fillEllipse(in: CGRect(x: 533, y: 536, width: 72, height: 72))
        }
        guard let image = context.makeImage() else { throw CocoaError(.coderInvalidValue) }
        if size == pixels { return image }
        let scaled = try canvas(pixels)
        scaled.interpolationQuality = .high
        scaled.draw(image, in: CGRect(x: 0, y: 0, width: pixels, height: pixels))
        guard let result = scaled.makeImage() else { throw CocoaError(.coderInvalidValue) }
        return result
    }

    static func main() throws {
        let folder = URL(fileURLWithPath: CommandLine.arguments[1], isDirectory: true)
        try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        for points in [16, 32, 128, 256, 512] {
            for scale in [1, 2] {
                let name = "icon_\(points)x\(points)\(scale == 2 ? "@2x" : "").png"
                let url = folder.appendingPathComponent(name)
                guard let destination = CGImageDestinationCreateWithURL(url as CFURL, "public.png" as CFString, 1, nil)
                else { throw CocoaError(.fileWriteUnknown) }
                CGImageDestinationAddImage(destination, try render(points * scale), nil)
                guard CGImageDestinationFinalize(destination) else { throw CocoaError(.fileWriteUnknown) }
            }
        }
    }
}
