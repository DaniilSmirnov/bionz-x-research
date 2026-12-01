import CoreImage
import CoreImage.CIFilterBuiltins
import Foundation
import ImageIO
import UIKit
import UniformTypeIdentifiers

/// A Film Sims recipe baked to a 33^3 RGBA float table (tools/gen_looks.py),
/// defined in post-gamma sRGB display space.
struct FilmLook: Identifiable, Hashable, Decodable {
    var id: String
    var name: String
    var size: Int
    var mono: Bool

    static let all: [FilmLook] = {
        guard let url = Bundle.main.url(forResource: "looks", withExtension: "json"),
              let d = try? Data(contentsOf: url),
              let list = try? JSONDecoder().decode([FilmLook].self, from: d) else { return [] }
        return list
    }()
    static let byId = Dictionary(uniqueKeysWithValues: all.map { ($0.id, $0) })

    /// The table as floats, RGBA, red fastest.
    var table: [Float]? {
        LookEngine.tableCache.value(id) {
            guard let url = Bundle.main.url(forResource: id, withExtension: "cube33"),
                  let d = try? Data(contentsOf: url) else { return nil }
            return d.withUnsafeBytes { Array($0.bindMemory(to: Float.self)) }
        }
    }
}

final class LockedCache<V> {
    private var store: [String: V] = [:]
    private var order: [String] = []
    private let lock = NSLock()
    private let limit: Int
    init(limit: Int) { self.limit = limit }

    func value(_ key: String, make: () -> V?) -> V? {
        lock.lock()
        if let v = store[key] { lock.unlock(); return v }
        lock.unlock()
        guard let v = make() else { return nil }
        lock.lock()
        store[key] = v
        order.append(key)
        if order.count > limit { store[order.removeFirst()] = nil }
        lock.unlock()
        return v
    }
}

/// The grading pipeline: pointwise stages (white balance, film base, paper,
/// tone, colour, fade) are baked into one 33^3 cube per settings; spatial
/// stages (halation, clarity, structure, sharpen, grain, vignette) run as Core
/// Image filters. Ported from the Android SpektraFilmEngine and Film Sims.
enum LookEngine {
    static let context = CIContext(options: [.cacheIntermediates: false])
    static let srgb = CGColorSpace(name: CGColorSpace.sRGB)!
    static let tableCache = LockedCache<[Float]>(limit: 16)
    static let cubeCache = LockedCache<Data>(limit: 24)
    static let N = 33

    // MARK: decode

    /// JPEG/HEIC, or a camera RAW (.ARW) through CIRAWFilter.
    static func load(_ data: Data, typeHint: String?) -> CIImage? {
        let hint = typeHint?.lowercased() ?? ""
        if hint.contains("raw") || hint.contains("arw"),
           let raw = CIRAWFilter(imageData: data, identifierHint: typeHint), let img = raw.outputImage {
            return img
        }
        if let img = CIImage(data: data, options: [.applyOrientationProperty: true]) { return img }
        if let raw = CIRAWFilter(imageData: data, identifierHint: typeHint), let img = raw.outputImage { return img }
        return nil
    }

    static func load(url: URL) -> CIImage? {
        guard let d = try? Data(contentsOf: url, options: .mappedIfSafe) else { return nil }
        let ext = url.pathExtension.lowercased()
        return load(d, typeHint: ext == "arw" ? "com.sony.arw-raw-image" : UTType(filenameExtension: ext)?.identifier)
    }

    static func scaled(_ img: CIImage, maxSide: CGFloat) -> CIImage {
        let side = max(img.extent.width, img.extent.height)
        guard side > maxSide else { return img }
        let f = CIFilter.lanczosScaleTransform()
        f.inputImage = img
        f.scale = Float(maxSide / side)
        f.aspectRatio = 1
        let out = f.outputImage ?? img
        return out.transformed(by: CGAffineTransform(translationX: -out.extent.minX, y: -out.extent.minY))
    }

    // MARK: render

    static func render(_ s: LookSettings, _ input: CIImage) -> CIImage {
        if s.isNeutral { return input }
        let extent = input.extent
        let minSide = min(extent.width, extent.height)
        var img = input

        if abs(s.exposure) > 0.5 {             // linear EV gain, keeps RAW headroom
            let f = CIFilter.exposureAdjust()
            f.inputImage = img
            f.ev = Float(s.exposure * 2 / 100)
            img = f.outputImage ?? img
        }

        if s.halation > 0.5 { img = halation(img, strength: s.halation / 100 * 1.15, minSide: minSide) }

        let cube = CIFilter.colorCubeWithColorSpace()
        cube.inputImage = img
        cube.cubeDimension = Float(N)
        cube.cubeData = cubeData(s)
        cube.colorSpace = srgb
        img = cube.outputImage ?? img

        if abs(s.clarity) > 0.5 { img = localContrast(img, amount: s.clarity / 100 * 0.9, radius: minSide / 28) }
        if abs(s.structure) > 0.5 { img = localContrast(img, amount: s.structure / 100 * 1.3, radius: max(3, minSide / 72)) }
        if s.sharpen > 0.5 {
            let f = CIFilter.sharpenLuminance()
            f.inputImage = img
            f.sharpness = Float(s.sharpen / 100 * 0.9)
            f.radius = Float(max(1.2, minSide / 1600))
            img = f.outputImage ?? img
        }
        if s.grain > 0.5 { img = grain(img, s: s, minSide: minSide) }
        if s.vignette > 0.5 {
            let f = CIFilter.vignetteEffect()
            f.inputImage = img
            f.center = CGPoint(x: extent.midX, y: extent.midY)
            f.radius = Float(hypot(extent.width, extent.height) * 0.42)
            f.intensity = Float(s.vignette / 100 * 0.85)
            f.falloff = 0.6
            img = f.outputImage ?? img
        }
        return img.cropped(to: extent)
    }

    /// Red-layer halation: bright areas scattered and bled back mostly into red.
    private static func halation(_ img: CIImage, strength: Double, minSide: CGFloat) -> CIImage {
        let lum = CIFilter.colorMatrix()
        lum.inputImage = img
        let w = CIVector(x: 0.35, y: 0.55, z: 0.10, w: 0)
        lum.rVector = w; lum.gVector = w; lum.bVector = w
        lum.aVector = CIVector(x: 0, y: 0, z: 0, w: 1)
        lum.biasVector = CIVector(x: -0.62, y: -0.62, z: -0.62, w: 0)
        let clamp = CIFilter.colorClamp()
        clamp.inputImage = lum.outputImage
        clamp.minComponents = CIVector(x: 0, y: 0, z: 0, w: 1)
        clamp.maxComponents = CIVector(x: 4, y: 4, z: 4, w: 1)
        let blur = CIFilter.gaussianBlur()
        blur.inputImage = clamp.outputImage?.clampedToExtent()
        blur.radius = Float(max(4, minSide / 30))
        let tint = CIFilter.colorMatrix()
        tint.inputImage = blur.outputImage?.cropped(to: img.extent)
        tint.rVector = CIVector(x: CGFloat(1.45 * strength), y: 0, z: 0, w: 0)
        tint.gVector = CIVector(x: CGFloat(0.28 * strength), y: 0, z: 0, w: 0)
        tint.bVector = CIVector(x: CGFloat(0.04 * strength), y: 0, z: 0, w: 0)
        tint.aVector = CIVector(x: 0, y: 0, z: 0, w: 0)
        let add = CIFilter.additionCompositing()
        add.inputImage = tint.outputImage
        add.backgroundImage = img
        return add.outputImage?.cropped(to: img.extent) ?? img
    }

    /// Positive: unsharp mask at a wide radius (clarity/structure). Negative: soften toward a blur.
    private static func localContrast(_ img: CIImage, amount: Double, radius: CGFloat) -> CIImage {
        if amount > 0 {
            let f = CIFilter.unsharpMask()
            f.inputImage = img.clampedToExtent()
            f.radius = Float(radius)
            f.intensity = Float(amount)
            return f.outputImage?.cropped(to: img.extent) ?? img
        }
        let blur = CIFilter.gaussianBlur()
        blur.inputImage = img.clampedToExtent()
        blur.radius = Float(radius / 2)
        let mix = CIFilter.dissolveTransition()
        mix.inputImage = img
        mix.targetImage = blur.outputImage?.cropped(to: img.extent)
        mix.time = Float(min(0.8, -amount * 0.6))
        return mix.outputImage?.cropped(to: img.extent) ?? img
    }

    /// Silver-halide grain: mono (or slightly chromatic) noise, soft-light blended so it
    /// lives in the midtones like the density weighting of the Android engine.
    private static func grain(_ img: CIImage, s: LookSettings, minSide: CGFloat) -> CIImage {
        var size = 0.85
        var mono = false
        if case .stock(let id) = s.base, let st = FilmStock.byId[id] { size = max(0.35, st.grainSize); mono = st.mono }
        if case .filmSim(let id) = s.base { mono = FilmLook.byId[id]?.mono ?? false }
        let amount = s.grain / 100 * size * 0.55
        guard let noise = CIFilter.randomGenerator().outputImage else { return img }
        // Grain clumps grow with the image so it reads the same on preview and export.
        let scale = max(1, minSide / 1800) * (0.7 + size * 0.6)
        var n = noise.transformed(by: CGAffineTransform(scaleX: scale, y: scale))
        let m = CIFilter.colorMatrix()
        m.inputImage = n
        let k = CGFloat(amount)
        if mono {
            m.rVector = CIVector(x: k, y: 0, z: 0, w: 0)
            m.gVector = CIVector(x: k, y: 0, z: 0, w: 0)
            m.bVector = CIVector(x: k, y: 0, z: 0, w: 0)
        } else {
            m.rVector = CIVector(x: k, y: k * 0.25, z: 0, w: 0)
            m.gVector = CIVector(x: k, y: 0, z: 0, w: 0)
            m.bVector = CIVector(x: k, y: -k * 0.25, z: 0, w: 0)
        }
        m.aVector = CIVector(x: 0, y: 0, z: 0, w: 0)
        m.biasVector = CIVector(x: 0.5 - k / 2, y: 0.5 - k / 2 + 0, z: 0.5 - k / 2, w: 1)
        n = m.outputImage ?? n
        let blur = CIFilter.gaussianBlur()
        blur.inputImage = n
        blur.radius = Float(0.45 * scale)
        let blend = CIFilter.softLightBlendMode()
        blend.inputImage = blur.outputImage?.cropped(to: img.extent)
        blend.backgroundImage = img
        return blend.outputImage?.cropped(to: img.extent) ?? img
    }

    // MARK: the cube

    static func cubeData(_ s: LookSettings) -> Data {
        var key = s
        // Spatial-only settings don't change the cube.
        key.halation = 0; key.grain = 0; key.clarity = 0; key.structure = 0
        key.sharpen = 0; key.vignette = 0; key.exposure = 0
        let k = (try? JSONEncoder().encode(key)).map { String(decoding: $0, as: UTF8.self) } ?? "\(key)"
        return cubeCache.value(k) { bakeCube(key) } ?? Data()
    }

    private static func toLin(_ v: Double) -> Double { v <= 0.04045 ? v / 12.92 : pow((v + 0.055) / 1.055, 2.4) }
    private static func toSRGB(_ v: Double) -> Double {
        let l = min(max(v, 0), 1)
        return l <= 0.0031308 ? 12.92 * l : 1.055 * pow(l, 1 / 2.4) - 0.055
    }

    private static func hdCurve(_ x: Double, _ gamma: Double, _ toe: Double, _ shoulder: Double) -> Double {
        if x <= 0.0001 { return 0 }
        let boosted = x * (1 + shoulder * 0.6)
        let compressed = boosted / (boosted + 0.42 + shoulder * 0.55)
        let mid = min(max(compressed * (1.42 + shoulder * 0.55), 0), 1.35)
        let curved = abs(gamma - 1) > 0.005 ? pow(mid, gamma) : mid
        return min(max(curved + toe * 0.025 * (1 - min(1, curved)), 0), 1.35)
    }

    private static func paperCurve(_ v: Double, _ contrast: Double, _ gain: Double, _ dMin: Double) -> Double {
        let c = min(max(contrast, 0.55), 1.75)
        let pivot = 0.22
        let x = v > 0.0001 ? pivot * pow(v / pivot, c) : 0
        let soft = x / (x + 0.85) * 1.85
        return min(max(soft * gain + dMin, 0), 1.25)
    }

    private static func sampleSim(_ t: [Float], _ r: Double, _ g: Double, _ b: Double) -> (Double, Double, Double) {
        let n = N - 1
        func axis(_ v: Double) -> (Int, Int, Double) {
            let x = min(max(v, 0), 1) * Double(n)
            let i = min(Int(x), n - 1)
            return (i, i + 1, x - Double(i))
        }
        let (r0, r1, fr) = axis(r), (g0, g1, fg) = axis(g), (b0, b1, fb) = axis(b)
        func at(_ ri: Int, _ gi: Int, _ bi: Int, _ c: Int) -> Double {
            Double(t[((bi * N + gi) * N + ri) * 4 + c])
        }
        var out = [0.0, 0.0, 0.0]
        for c in 0..<3 {
            let c00 = at(r0, g0, b0, c) * (1 - fr) + at(r1, g0, b0, c) * fr
            let c10 = at(r0, g1, b0, c) * (1 - fr) + at(r1, g1, b0, c) * fr
            let c01 = at(r0, g0, b1, c) * (1 - fr) + at(r1, g0, b1, c) * fr
            let c11 = at(r0, g1, b1, c) * (1 - fr) + at(r1, g1, b1, c) * fr
            let c0 = c00 * (1 - fg) + c10 * fg
            let c1 = c01 * (1 - fg) + c11 * fg
            out[c] = c0 * (1 - fb) + c1 * fb
        }
        return (out[0], out[1], out[2])
    }

    /// Emulsion (matrix, H&D, DIR) + print paper for one linear RGB triple.
    private static func stockChain(_ st: FilmStock, _ paper: PrintPaper, dirK: Double, paperContrast: Double,
                                   _ r: Double, _ g: Double, _ b: Double) -> (Double, Double, Double) {
        let m = st.matrix
        let er = max(0, m[0] * r + m[1] * g + m[2] * b)
        let eg = max(0, m[3] * r + m[4] * g + m[5] * b)
        let eb = max(0, m[6] * r + m[7] * g + m[8] * b)
        var dr = hdCurve(er, st.gamma.0, st.toe, st.shoulder)
        var dg = hdCurve(eg, st.gamma.1, st.toe, st.shoulder)
        var db = hdCurve(eb, st.gamma.2, st.toe, st.shoulder)
        if dirK > 0.001 && !st.mono {
            let d = st.dir
            let ir = d[0] * dr + d[1] * dg + d[2] * db
            let ig = d[3] * dr + d[4] * dg + d[5] * db
            let ib = d[6] * dr + d[7] * dg + d[8] * db
            let nr = min(max(dr - dirK * (ir - dr * 0.25), 0), 1.35)
            let ng = min(max(dg - dirK * (ig - dg * 0.25), 0), 1.35)
            let nb = min(max(db - dirK * (ib - db * 0.25), 0), 1.35)
            dr = nr; dg = ng; db = nb
        }
        return (paperCurve(dr, paperContrast, paper.gain.0, paper.dMin.0),
                paperCurve(dg, paperContrast, paper.gain.1, paper.dMin.1),
                paperCurve(db, paperContrast, paper.gain.2, paper.dMin.2))
    }

    /// Input gain that puts 18 % grey back at 18 % after the stock + paper chain.
    /// The Android engine has no such step and renders a JPEG about 1.5 stops bright.
    private static func greyGain(_ st: FilmStock, _ paper: PrintPaper, dirK: Double, paperContrast: Double) -> Double {
        func lum(_ k: Double) -> Double {
            let (r, g, b) = stockChain(st, paper, dirK: dirK, paperContrast: paperContrast, 0.18 * k, 0.18 * k, 0.18 * k)
            return 0.2126 * r + 0.7152 * g + 0.0722 * b
        }
        var lo = 0.05, hi = 4.0
        for _ in 0..<40 {
            let mid = (lo + hi) / 2
            if lum(mid) > 0.18 { hi = mid } else { lo = mid }
        }
        return (lo + hi) / 2
    }

    private static func bakeCube(_ s: LookSettings) -> Data {
        let paper = PrintPaper.byId[s.paperId] ?? PrintPaper.all[0]
        let warm = s.warmth / 100, tint = s.tint / 100
        let wbR = min(max(1 + warm * 0.28 + tint * 0.08, 0.45), 2.2)
        let wbG = min(max(1 - abs(warm) * 0.03 - tint * 0.16, 0.45), 2.2)
        let wbB = min(max(1 - warm * 0.28 + tint * 0.08, 0.45), 2.2)
        let hi = s.highlights / 100, sh = s.shadows / 100, wh = s.whites / 100, bl = s.blacks / 100
        let vib = s.vibrance / 100
        let fadeLift = s.fade / 100 * 0.085
        let strength = s.strength / 100
        let contrastK = 1 + s.contrast * 0.45 / 100

        var stock: FilmStock?
        var sim: [Float]?
        var mono = false
        var satMul = 1 + s.saturation * 0.7 / 100
        switch s.base {
        case .stock(let id):
            stock = FilmStock.byId[id] ?? FilmStock.all[1]
            if stock!.id == "neutral" { stock = nil }
            if let st = stock {
                mono = st.mono
                satMul = mono ? 0 : min(max(st.chromaGain * (1 + s.saturation * 0.7 / 100), 0), 2.2)
            }
        case .filmSim(let id):
            sim = FilmLook.byId[id]?.table
            mono = FilmLook.byId[id]?.mono ?? false
        case .none: break
        }
        let dirK = s.dirCouplers / 100 * 0.65
        let paperContrast = paper.contrast * contrastK
        let greyK = stock.map { greyGain($0, paper, dirK: dirK, paperContrast: paperContrast) } ?? 1

        var out = [Float](repeating: 1, count: N * N * N * 4)
        for bi in 0..<N {
            for gi in 0..<N {
                for ri in 0..<N {
                    let sr = Double(ri) / Double(N - 1), sg = Double(gi) / Double(N - 1), sb = Double(bi) / Double(N - 1)
                    let lr = toLin(sr) * wbR, lg = toLin(sg) * wbG, lb = toLin(sb) * wbB
                    var r = lr, g = lg, b = lb

                    if let st = stock {
                        let (pr, pg, pb) = stockChain(st, paper, dirK: dirK, paperContrast: paperContrast,
                                                      r * greyK, g * greyK, b * greyK)
                        r = r + (pr - r) * strength
                        g = g + (pg - g) * strength
                        b = b + (pb - b) * strength
                    } else {
                        if let t = sim {
                            let (fr, fg, fb) = sampleSim(t, toSRGB(r), toSRGB(g), toSRGB(b))
                            r = r + (toLin(fr) - r) * strength
                            g = g + (toLin(fg) - g) * strength
                            b = b + (toLin(fb) - b) * strength
                        }
                        if abs(contrastK - 1) > 0.001 {
                            let pivot = 0.18
                            r = r > 0 ? pivot * pow(r / pivot, contrastK) : 0
                            g = g > 0 ? pivot * pow(g / pivot, contrastK) : 0
                            b = b > 0 ? pivot * pow(b / pivot, contrastK) : 0
                        }
                    }

                    // Highlights / shadows / whites / blacks
                    let lum = min(max(0.2126 * r + 0.7152 * g + 0.0722 * b, 0), 1.5)
                    if lum > 0.0005 && (abs(hi) > 0.005 || abs(sh) > 0.005 || abs(wh) > 0.005 || abs(bl) > 0.005) {
                        let t = min(lum, 1), omt = 1 - t
                        let shM = omt * omt, hiM = t * t, blM = shM * shM, whM = hiM * t
                        let target = max(0, lum + sh * 0.24 * shM + hi * 0.22 * hiM + bl * 0.16 * blM + wh * 0.20 * whM)
                        let k = min(max(target / lum, 0.28), 2.8)
                        r *= k; g *= k; b *= k
                    }

                    // Saturation + skin-protected vibrance
                    let post = 0.2126 * r + 0.7152 * g + 0.0722 * b
                    var eff = mono ? 0 : satMul
                    if !mono && abs(vib) > 0.005 {
                        let mx = max(r, g, b), mn = min(r, g, b)
                        let sat = mx > 0.001 ? min(max((mx - mn) / mx, 0), 1) : 0
                        let skin = (r > g && g > b) ? 0.55 : 1
                        eff = min(max(eff * (1 + vib * 0.65 * (1 - sat) * skin), 0), 2.4)
                    }
                    if eff != 1 {
                        r = post + (r - post) * eff
                        g = post + (g - post) * eff
                        b = post + (b - post) * eff
                    }

                    if fadeLift > 0 {
                        let comp = 1 - fadeLift
                        r = r * comp + fadeLift * (1 + paper.dMin.0 * 4)
                        g = g * comp + fadeLift * (1 + paper.dMin.1 * 4)
                        b = b * comp + fadeLift * (1 + paper.dMin.2 * 4)
                    }

                    let i = ((bi * N + gi) * N + ri) * 4
                    out[i] = Float(toSRGB(r)); out[i + 1] = Float(toSRGB(g)); out[i + 2] = Float(toSRGB(b))
                }
            }
        }
        return out.withUnsafeBufferPointer { Data(buffer: $0) }
    }

    // MARK: output

    static func uiImage(_ img: CIImage) -> UIImage? {
        guard let cg = context.createCGImage(img, from: img.extent, format: .RGBA8, colorSpace: srgb) else { return nil }
        return UIImage(cgImage: cg)
    }

    static func jpeg(_ img: CIImage, quality: Double = 0.93) -> Data? {
        context.jpegRepresentation(of: img, colorSpace: srgb,
                                   options: [kCGImageDestinationLossyCompressionQuality as CIImageRepresentationOption: quality])
    }

    /// 64-bin R, G, B and luma histograms of a (small) image, normalised to 0…1.
    static func histogram(_ img: CIImage) -> [[Double]] {
        let small = scaled(img, maxSide: 256)
        let w = Int(small.extent.width), h = Int(small.extent.height)
        guard w > 0, h > 0 else { return [] }
        var buf = [UInt8](repeating: 0, count: w * h * 4)
        context.render(small, toBitmap: &buf, rowBytes: w * 4, bounds: small.extent, format: .RGBA8, colorSpace: srgb)
        var bins = Array(repeating: Array(repeating: 0.0, count: 64), count: 4)
        for p in stride(from: 0, to: buf.count, by: 4) {
            let r = Int(buf[p]), g = Int(buf[p + 1]), b = Int(buf[p + 2])
            bins[0][r >> 2] += 1; bins[1][g >> 2] += 1; bins[2][b >> 2] += 1
            bins[3][min(255, (54 * r + 183 * g + 19 * b) >> 8) >> 2] += 1
        }
        let peak = max(1, bins.flatMap { $0[1..<63] }.max() ?? 1)
        return bins.map { $0.map { min(1, $0 / peak) } }
    }
}
