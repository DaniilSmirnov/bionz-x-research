import Foundation
import Observation

/// Everything that defines a graded look. Slider ranges follow the Android
/// Look Lab (SpektraFilm): -100…100, or 0…100 for one-sided effects.
struct LookSettings: Codable, Hashable {
    enum Base: Codable, Hashable {
        case none
        case filmSim(String)      // baked Film Sims recipe (Looks/*.cube33)
        case stock(String)        // SpektraFilm emulsion + print paper
    }

    var base: Base = .none
    var paperId: String = "endura"
    var strength: Double = 100       // 0…100, how much of the film base is mixed in
    // Film
    var dirCouplers: Double = 0      // 0…100
    var halation: Double = 0         // 0…100
    var grain: Double = 0            // 0…100
    var fade: Double = 0             // 0…100
    // Light
    var exposure: Double = 0
    var contrast: Double = 0
    var highlights: Double = 0
    var shadows: Double = 0
    var whites: Double = 0
    var blacks: Double = 0
    // Color
    var warmth: Double = 0
    var tint: Double = 0
    var vibrance: Double = 0
    var saturation: Double = 0
    // Detail
    var structure: Double = 0
    var clarity: Double = 0
    var sharpen: Double = 0          // 0…100
    var vignette: Double = 0         // 0…100

    static let neutral = LookSettings()

    var isNeutral: Bool { self == .neutral }

    /// Defaults the Android app uses when a stock is picked.
    static func stockDefaults(_ id: String) -> LookSettings {
        var s = LookSettings()
        s.base = .stock(id)
        s.dirCouplers = 35
        // No grain by default: built-in film presets stay clean, grain is opt-in via the slider.
        s.halation = id == "cinestill_800t" ? 45 : 8
        return s
    }

    static func filmSim(_ id: String) -> LookSettings {
        var s = LookSettings()
        s.base = .filmSim(id)
        return s
    }

    var baseName: String {
        switch base {
        case .none: return "Без плёнки"
        case .filmSim(let id): return FilmLook.byId[id]?.name ?? id
        case .stock(let id): return FilmStock.byId[id]?.name ?? id
        }
    }
}

/// SpektraFilm emulsion (ported from the Android SpektraFilmEngine.kt).
struct FilmStock: Identifiable, Hashable {
    var id: String
    var name: String
    var note: String
    var mono = false
    var matrix: [Double]
    var gamma: (Double, Double, Double)
    var toe: Double
    var shoulder: Double
    var dir: [Double]
    var chromaGain: Double
    var grainSize: Double

    static func == (a: FilmStock, b: FilmStock) -> Bool { a.id == b.id }
    func hash(into h: inout Hasher) { h.combine(id) }

    static let all: [FilmStock] = [
        FilmStock(id: "neutral", name: "Neutral Digital", note: "Без эмульсии, только бумага и ползунки",
                  matrix: [1, 0, 0, 0, 1, 0, 0, 0, 1], gamma: (1, 1, 1), toe: 0, shoulder: 0,
                  dir: [0, 0, 0, 0, 0, 0, 0, 0, 0], chromaGain: 1, grainSize: 0),
        FilmStock(id: "portra_400", name: "Kodak Portra 400", note: "Естественная кожа, мягкие света",
                  matrix: [0.96, 0.06, -0.02, -0.02, 0.99, 0.03, 0.01, 0.05, 0.94], gamma: (0.94, 0.96, 0.99),
                  toe: 0.14, shoulder: 0.36, dir: [0, 0.24, 0.10, 0.22, 0, 0.18, 0.08, 0.20, 0], chromaGain: 0.96, grainSize: 0.85),
        FilmStock(id: "portra_160", name: "Kodak Portra 160", note: "Мелкое зерно, пастельный портрет",
                  matrix: [0.95, 0.06, -0.01, -0.01, 0.98, 0.03, 0.01, 0.04, 0.95], gamma: (0.90, 0.92, 0.95),
                  toe: 0.16, shoulder: 0.40, dir: [0, 0.20, 0.08, 0.18, 0, 0.15, 0.06, 0.16, 0], chromaGain: 0.91, grainSize: 0.58),
        FilmStock(id: "gold_200", name: "Kodak Gold 200", note: "Золотистое тепло, сочные средние тона",
                  matrix: [1.03, 0.02, -0.05, -0.03, 0.97, 0.06, 0.02, 0.03, 0.95], gamma: (1.05, 1.02, 0.98),
                  toe: 0.12, shoulder: 0.28, dir: [0, 0.28, 0.14, 0.24, 0, 0.20, 0.10, 0.22, 0], chromaGain: 1.12, grainSize: 1.02),
        FilmStock(id: "ektar_100", name: "Kodak Ektar 100", note: "Очень яркие пейзажи, глубокие красные",
                  matrix: [1.06, -0.03, -0.03, -0.04, 1.04, 0, 0, -0.04, 1.04], gamma: (1.14, 1.12, 1.15),
                  toe: 0.08, shoulder: 0.20, dir: [0, 0.34, 0.18, 0.30, 0, 0.26, 0.16, 0.28, 0], chromaGain: 1.24, grainSize: 0.50),
        FilmStock(id: "vision3_250d", name: "Kodak Vision3 250D", note: "Кино ECN-2, широкий диапазон",
                  matrix: [0.97, 0.04, -0.01, -0.01, 0.97, 0.04, 0.02, 0.04, 0.94], gamma: (0.88, 0.90, 0.92),
                  toe: 0.20, shoulder: 0.44, dir: [0, 0.22, 0.10, 0.20, 0, 0.18, 0.10, 0.18, 0], chromaGain: 0.98, grainSize: 0.92),
        FilmStock(id: "cinestill_800t", name: "CineStill 800T", note: "Вольфрам, красный ореол вокруг огней",
                  matrix: [0.95, 0.02, 0.03, 0.01, 0.96, 0.03, 0.03, 0.06, 0.91], gamma: (1.02, 1.00, 1.08),
                  toe: 0.15, shoulder: 0.30, dir: [0, 0.22, 0.14, 0.18, 0, 0.20, 0.12, 0.22, 0], chromaGain: 1.04, grainSize: 1.25),
        FilmStock(id: "pro_400h", name: "Fuji Pro 400H", note: "Мятно-голубые тени, воздушные средние",
                  matrix: [0.92, 0.07, 0.01, -0.02, 1.01, 0.01, -0.01, 0.05, 0.96], gamma: (0.91, 0.95, 0.94),
                  toe: 0.18, shoulder: 0.38, dir: [0, 0.22, 0.10, 0.18, 0, 0.16, 0.10, 0.18, 0], chromaGain: 0.93, grainSize: 0.80),
        FilmStock(id: "velvia_50", name: "Fujichrome Velvia 50", note: "Контрастный слайд",
                  matrix: [1.08, -0.05, -0.03, -0.04, 1.05, -0.01, -0.02, -0.03, 1.05], gamma: (1.24, 1.20, 1.25),
                  toe: 0.06, shoulder: 0.16, dir: [0, 0.32, 0.18, 0.28, 0, 0.24, 0.18, 0.26, 0], chromaGain: 1.28, grainSize: 0.45),
        FilmStock(id: "hp5_400", name: "Ilford HP5 Plus 400", note: "Классический ч/б негатив", mono: true,
                  matrix: [0.27, 0.61, 0.12, 0.27, 0.61, 0.12, 0.27, 0.61, 0.12], gamma: (1.08, 1.08, 1.08),
                  toe: 0.14, shoulder: 0.30, dir: [0, 0, 0, 0, 0, 0, 0, 0, 0], chromaGain: 0, grainSize: 1.35),
    ]
    static let byId = Dictionary(uniqueKeysWithValues: all.map { ($0.id, $0) })
}

struct PrintPaper: Identifiable, Hashable {
    var id: String
    var name: String
    var note: String
    var contrast: Double
    var dMin: (Double, Double, Double)
    var gain: (Double, Double, Double)

    static func == (a: PrintPaper, b: PrintPaper) -> Bool { a.id == b.id }
    func hash(into h: inout Hasher) { h.combine(id) }

    static let all: [PrintPaper] = [
        PrintPaper(id: "endura", name: "Kodak Endura", note: "Тёплая RA-4, мягкие тени",
                   contrast: 1.06, dMin: (0.012, 0.010, 0.006), gain: (1.02, 1.00, 0.97)),
        PrintPaper(id: "crystal_archive", name: "Fuji Crystal Archive", note: "Чистые белые, холодный контраст",
                   contrast: 1.10, dMin: (0.006, 0.010, 0.013), gain: (0.98, 1.01, 1.03)),
        PrintPaper(id: "neutral_scan", name: "Neutral Scan", note: "Ровный скан без оттенка",
                   contrast: 1.00, dMin: (0, 0, 0), gain: (1, 1, 1)),
        PrintPaper(id: "warm_silver", name: "Warm Silver Gelatin", note: "Глубокие чёрные, слоновая кость",
                   contrast: 1.12, dMin: (0.014, 0.011, 0.004), gain: (1.03, 1.00, 0.93)),
    ]
    static let byId = Dictionary(uniqueKeysWithValues: all.map { ($0.id, $0) })
}

/// A look the user saved under a name.
struct SavedLook: Codable, Identifiable, Hashable {
    var id = UUID()
    var name: String
    var settings: LookSettings
}

/// An export the user made (for the "Недавние правки" list).
struct RecentEdit: Codable, Identifiable, Hashable {
    var id = UUID()
    var name: String
    var lookName: String
    var date: Date
    var thumb: String       // file name in the previews cache
}

/// Built-in looks shown on the Looks tab.
struct LookCard: Identifiable, Hashable {
    var id: String
    var name: String
    var note: String
    var group: String
    var settings: LookSettings

    static var builtIn: [LookCard] {
        FilmLook.all.map {
            LookCard(id: "sim:\($0.id)", name: $0.name, note: "Film Sims (как в моде камеры)",
                     group: "Film Sims", settings: .filmSim($0.id))
        } + FilmStock.all.filter { $0.id != "neutral" }.map {
            LookCard(id: "stock:\($0.id)", name: $0.name, note: $0.note, group: "SpektraFilm",
                     settings: .stockDefaults($0.id))
        }
    }
}

@MainActor
@Observable
final class LookLibrary {
    private(set) var saved: [SavedLook] = []
    private(set) var recent: [RecentEdit] = []
    /// Applied to every photo that arrives from the camera (a graded copy is saved next to the original).
    var autoApply: SavedLook? { didSet { persist() } }

    private let url: URL = {
        let dir = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask)[0]
        try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        return dir.appendingPathComponent("looks.json")
    }()

    private struct Disk: Codable {
        var saved: [SavedLook]
        var recent: [RecentEdit]
        var autoApply: SavedLook?
    }

    init() {
        if let d = try? Data(contentsOf: url), let disk = try? JSONDecoder().decode(Disk.self, from: d) {
            saved = disk.saved
            recent = disk.recent
            autoApply = disk.autoApply
        }
    }

    func save(_ look: SavedLook) {
        if let i = saved.firstIndex(where: { $0.id == look.id }) { saved[i] = look } else { saved.insert(look, at: 0) }
        if autoApply?.id == look.id { autoApply = look }
        persist()
    }

    func delete(_ look: SavedLook) {
        saved.removeAll { $0.id == look.id }
        if autoApply?.id == look.id { autoApply = nil }
        persist()
    }

    func addRecent(_ e: RecentEdit) {
        recent.insert(e, at: 0)
        if recent.count > 40 { recent.removeLast(recent.count - 40) }
        persist()
    }

    private func persist() {
        let disk = Disk(saved: saved, recent: recent, autoApply: autoApply)
        if let d = try? JSONEncoder().encode(disk) { try? d.write(to: url, options: .atomic) }
    }
}
