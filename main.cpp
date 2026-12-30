#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define _SILENCE_EXPERIMENTAL_COROUTINE_DEPRECATION_WARNINGS

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <onnxruntime_cxx_api.h>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Media.Ocr.h>
#include <winrt/Windows.Globalization.h>
#include <winrt/Windows.Storage.Streams.h>

#include <string>
#include <cstring>
#include <algorithm>
#include <vector>
#include <cmath>
#include <cstdint>
#include <array>
#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "windowsapp.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")

namespace WGC = winrt::Windows::Graphics::Capture;
namespace WDX = winrt::Windows::Graphics::DirectX;
namespace WDXD = winrt::Windows::Graphics::DirectX::Direct3D11;

static HWND g_status = nullptr;
static HWND g_target = nullptr;

static ID3D11Device* g_d3dDevice = nullptr;
static ID3D11DeviceContext* g_d3dContext = nullptr;
static ID3D11Texture2D* g_staging = nullptr;

static WGC::GraphicsCaptureItem g_item{ nullptr };
static WGC::Direct3D11CaptureFramePool g_framePool{ nullptr };
static WGC::GraphicsCaptureSession g_session{ nullptr };

static HBITMAP g_previewBitmap = nullptr;
static void* g_previewBits = nullptr;

static int g_width = 0;
static int g_height = 0;

static bool g_captureStarted = false;
static bool g_frameReady = false;

// Tracking state
static bool g_selecting = false;
static bool g_tracking = false;
static bool g_trackValid = false;

static int g_selectStartX = 0;
static int g_selectStartY = 0;
static int g_selectEndX = 0;
static int g_selectEndY = 0;

static int g_trackX = 0;
static int g_trackY = 0;

static int g_templateW = 0;
static int g_templateH = 0;

static std::vector<uint8_t> g_template;

static constexpr int SEARCH_RADIUS = 110;
static constexpr int SEARCH_STEP = 4;
static constexpr int TEMPLATE_SAMPLE_STEP = 3;

static constexpr int MAX_TEMPLATE_WIDTH = 240;
static constexpr int MAX_TEMPLATE_HEIGHT = 300;


static constexpr double MAX_TRACK_ERROR = 58.0;

// Automatic scene landmarks. This scan is deliberately diagnostic-only:
// it labels color regions but never moves the player based on an unverified guess.
struct LandmarkBox {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;
    int kind = 0; // 1=yellow, 2=blue, 3=green
    int area = 0;
};

static std::vector<LandmarkBox> g_landmarks;
static ULONGLONG g_lastSceneScan = 0;
static DWORD g_sceneScanMs = 0;
static bool g_showLandmarks = false;
static constexpr int SCENE_SCAN_STEP = 4;

// A self-avatar proposal is generated automatically from the expected
// third-person camera region. It is diagnostic until validated on real frames.
struct PlayerCandidate {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;
    double score = 0.0;
    bool valid = false;
};

static PlayerCandidate g_playerCandidate{};
static ULONGLONG g_lastPlayerScan = 0;
static DWORD g_playerScanMs = 0;
static int g_playerCandidateStableFrames = 0;
static bool g_showPlayerCandidate = false;
static constexpr int PLAYER_SCAN_INTERVAL_MS = 350;

// Roblox-specific character detector (YOLO26n Cheetah exported to ONNX).
static constexpr int MODEL_INPUT_WIDTH = 1024;
static constexpr int MODEL_INPUT_HEIGHT = 576;
static constexpr ULONGLONG MODEL_SUBMIT_INTERVAL_MS = 220;
static constexpr float MODEL_CONFIDENCE_THRESHOLD = 0.25f;

struct CharacterDetection {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;
    float confidence = 0.0f;
    float playerLikelihood = 0.0f;
    bool likelyLocalPlayer = false;
};

static std::unique_ptr<Ort::Env> g_ortEnv;
static std::unique_ptr<Ort::Session> g_ortSession;
static std::atomic<bool> g_detectorStop{ false };
static std::atomic<bool> g_detectorReady{ false };
static std::thread g_detectorThread;

static std::mutex g_detectorQueueMutex;
static std::condition_variable g_detectorCv;
static std::vector<uint8_t> g_detectorQueuedFrame;
static int g_detectorQueuedWidth = 0;
static int g_detectorQueuedHeight = 0;
static uint64_t g_detectorQueuedSequence = 0;

static std::mutex g_characterResultsMutex;
static std::vector<CharacterDetection> g_characterDetections;
static DWORD g_detectorInferenceMs = 0;
static ULONGLONG g_lastDetectorSubmit = 0;
static ULONGLONG g_lastDetectorStatus = 0;
static bool g_detectorFailed = false;


// A candidate must persist across multiple fresh inference results before it
// is shown as stable. This is still not proof of boss identity.
static CharacterDetection g_targetCandidate{};
static bool g_targetCandidateValid = false;
static int g_targetCandidateStableFrames = 0;
static float g_targetCandidateScore = 0.0f;

// Windows built-in OCR diagnostics. This reads visible UI text from captured
// frames so later combat logic can use verified HP, cooldown and buff signals.
namespace WOCR = winrt::Windows::Media::Ocr;
namespace WGL = winrt::Windows::Globalization;
namespace WGI = winrt::Windows::Graphics::Imaging;
namespace WSS = winrt::Windows::Storage::Streams;

struct OcrOverlayLine {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;
    std::wstring text;
    float redPixelRatio = 0.0f;
    bool redTextCandidate = false;
};

static std::mutex g_ocrQueueMutex;
static std::condition_variable g_ocrCv;
static std::vector<uint8_t> g_ocrQueuedPixels;
static int g_ocrQueuedWidth = 0;
static int g_ocrQueuedHeight = 0;

static std::mutex g_ocrResultsMutex;
static std::vector<OcrOverlayLine> g_ocrLines;
static ULONGLONG g_ocrLastResult = 0;
static DWORD g_ocrLastMs = 0;
static int g_ocrImageWidth = 0;
static int g_ocrImageHeight = 0;

static std::atomic<bool> g_ocrStop{ false };
static std::atomic<bool> g_ocrReady{ false };
static std::atomic<bool> g_ocrFailed{ false };
static std::thread g_ocrThread;
static ULONGLONG g_lastOcrSubmit = 0;
static constexpr ULONGLONG OCR_SUBMIT_INTERVAL_MS = 1200;
static constexpr size_t OCR_MAX_FRAME_BYTES = 48u * 1024u * 1024u;

// Parsed HUD values are diagnostic candidates only. Screen position and
// repeated sightings are retained so later combat logic can verify each role.
enum class ConsumableProfileKind : int {
    Unknown = 0,
    Bravery,
    HelpFromVoid,
    RainingCloud,
    FlamingMoon,
    FaceSteak,
    PapyrusSpaghetti,
    ButterscochPie,
    PopatoChisps,
    TemmieFlakes,
    HeartDonut,
    SoulOfKindness,
    SPotion,
    HotCat,
    XSoul,
    SanzuBean,
    MonsterCandy,
    NiceCream,
    LegendaryHero,
    AstronautFood,
    LancerCookie,
    DarkCandy
};

enum class HpSignalSubject : int {
    Unknown = 0,
    Player,
    Boss
};

enum class HudSignalKind : int {
    Hp = 1,
    Level,
    Tp,
    Cooldown,
    Buff,
    Consumable,
    Loadout,
    ItemSet,
    ArmorSet,
    LoadoutSlot,
    WeaponSlot,
    ArmorSlot,
    Equipped,
    EmptySlot,
    BossName
};

struct HudSignal {
    HudSignalKind kind = HudSignalKind::Hp;
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;
    uint64_t primary = 0;
    uint64_t secondary = 0;
    bool hasSecondary = false;
    int stableFrames = 1;
    ULONGLONG lastSeen = 0;
    std::wstring sourceText;
    ConsumableProfileKind consumableProfile = ConsumableProfileKind::Unknown;
    HpSignalSubject hpSubject = HpSignalSubject::Unknown;
    std::wstring bossName;
    bool inferredCooldownByColor = false;
};

enum class ConsumableAvailability : int {
    Unknown = 0,
    ReadyCandidate,
    CooldownCandidate
};

struct ConsumableState {
    ConsumableProfileKind kind = ConsumableProfileKind::Unknown;
    ConsumableAvailability availability = ConsumableAvailability::Unknown;
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;
    int stableFrames = 1;
    ULONGLONG lastSeen = 0;
    std::wstring name;
    bool visibleThisScan = false;
};

static constexpr ULONGLONG CONSUMABLE_STATE_TTL_MS = 5ull * 60ull * 1000ull;

// A loadout snapshot groups OCR rows into sections. It never clicks or changes
// equipment; it only records what the menu visibly presents.
enum class LoadoutRowKind : int {
    MenuTitle = 0,
    WeaponSection,
    ArmorSection,
    ItemSetSection,
    ArmorSetSection,
    SetSelector,
    EquippedMarker,
    EmptyMarker,
    WeaponEntryCandidate,
    ArmorEntryCandidate,
    UnknownEntryCandidate
};

struct LoadoutRow {
    LoadoutRowKind kind = LoadoutRowKind::UnknownEntryCandidate;
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;
    int setNumber = 0;
    bool activeCandidate = false;
    int stableFrames = 1;
    ULONGLONG lastSeen = 0;
    std::wstring text;
};

struct LoadoutSnapshot {
    bool visible = false;
    ULONGLONG lastSeen = 0;
    std::vector<LoadoutRow> rows;
};

enum class KeybindActionKind : int {
    Skill = 0,
    Special,
    Food,
    Item,
    Attack
};

struct KeybindBinding {
    KeybindActionKind kind = KeybindActionKind::Skill;
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;
    int stableFrames = 1;
    ULONGLONG lastSeen = 0;
    std::wstring key;
    std::wstring sourceText;
    bool explicitUnbound = false;
};

struct KeybindSnapshot {
    bool visible = false; // true only while the menu is visible
    ULONGLONG lastSeen = 0; // time of last successful menu scan
    std::vector<KeybindBinding> bindings;
};

static constexpr ULONGLONG LOADOUT_CACHE_TTL_MS = 5ull * 60ull * 1000ull;
static constexpr ULONGLONG KEYBIND_CACHE_TTL_MS = 15ull * 60ull * 1000ull;

static bool IsAsciiWordChar(wchar_t ch) {
    return (ch >= L'A' && ch <= L'Z') ||
        (ch >= L'0' && ch <= L'9');
}

static std::wstring UpperAscii(std::wstring value) {
    for (auto& ch : value) {
        if (ch >= L'a' && ch <= L'z') {
            ch = static_cast<wchar_t>(ch - L'a' + L'A');
        }
    }
    return value;
}

static bool HasHudWord(const std::wstring& text, const wchar_t* word) {
    const std::wstring normalized = UpperAscii(text);
    const std::wstring needle(word);
    size_t position = normalized.find(needle);

    while (position != std::wstring::npos) {
        const size_t end = position + needle.size();
        const bool leftBoundary = position == 0 ||
            !IsAsciiWordChar(normalized[position - 1]);
        const bool rightBoundary = end >= normalized.size() ||
            !IsAsciiWordChar(normalized[end]);

        if (leftBoundary && rightBoundary) {
            return true;
        }
        position = normalized.find(needle, position + 1);
    }

    return false;
}

static bool HasHudPhrase(const std::wstring& text, const wchar_t* phrase) {
    return UpperAscii(text).find(phrase) != std::wstring::npos;
}

static bool HasHudWordOrPlural(const std::wstring& text, const wchar_t* word) {
    if (HasHudWord(text, word)) return true;
    std::wstring plural(word);
    plural += L"S";
    return HasHudWord(text, plural.c_str());
}

static std::vector<uint64_t> ExtractHudNumbers(const std::wstring& text);

static bool HasNumberedHudLabel(const std::wstring& text, const wchar_t* label, uint64_t maxValue) {
    if (!HasHudWord(text, label)) return false;
    const auto numbers = ExtractHudNumbers(text);
    return !numbers.empty() && numbers.front() >= 1 && numbers.front() <= maxValue;
}

struct ConsumableEffectProfile {
    ConsumableProfileKind kind = ConsumableProfileKind::Unknown;
    const wchar_t* name = L"Unknown item";
    int healMaxHpPercent = 0;
    int healMissingHpPercent = 0;
    int healOverTimeSeconds = 0;
    int hpCostPercent = 0;
    int attackBuffPercent = 0;
    int attackBuffSeconds = 0;
    int damageReductionPercent = 0;
    int damageReductionSeconds = 0;
    bool attackPenaltyWhileCooldown = false;
    int healFixedAmount = 0;
    int attackPenaltyPercent = 0;
    int jumpPowerBonus = 0;
};

// Cooldown values are intentionally not hard-coded: the available item
// references disagree on several timers, so the live in-game cooldown must
// be read before any item can be scheduled.
static const ConsumableEffectProfile* FindConsumableEffectProfile(
    const std::wstring& sourceText
) {
    static const ConsumableEffectProfile profiles[] = {
        {
            ConsumableProfileKind::Bravery,
            L"Multiversal Soul of Bravery",
            25, 0, 0, 0, 10, 15, 0, 0, false
        },
        {
            ConsumableProfileKind::HelpFromVoid,
            L"Help from the Void",
            0, 31, 0, 0, 0, 0, 50, 8, false
        },
        {
            ConsumableProfileKind::RainingCloud,
            L"Raining Cloud Cookie",
            200, 0, 8, 0, 0, 0, 0, 0, true, 0, 50
        },
        {
            ConsumableProfileKind::FlamingMoon,
            L"Flaming Moon Cookie",
            30, 0, 5, 10, 0, 0, 0, 0, false
        },
        {
            ConsumableProfileKind::FaceSteak,
            L"Face Steak",
            0, 0, 0, 0, 0, 0, 0, 0, false, 5000
        },
        {
            ConsumableProfileKind::PapyrusSpaghetti,
            L"Papyrus Spagetti",
            0, 0, 0, 0, 0, 0, 0, 0, false, 40000, 0, 4
        },
        {
            ConsumableProfileKind::ButterscochPie,
            L"Butterscoch Pie",
            0, 0, 0, 0, 0, 0, 0, 0, false, 50000
        },
        {
            ConsumableProfileKind::PopatoChisps,
            L"Popato Chisps",
            0, 0, 0, 0, 0, 0, 0, 0, false, 100000
        },
        {
            ConsumableProfileKind::TemmieFlakes,
            L"Temmie Flakes",
            0, 0, 0, 0, 0, 0, 0, 0, false, 125000, 0, 5
        },
        {
            ConsumableProfileKind::HeartDonut,
            L"Heart Donut",
            0, 0, 0, 0, 0, 0, 0, 0, false, 700000
        },
        {
            ConsumableProfileKind::SoulOfKindness,
            L"Soul of Kindness",
            15, 0, 0, 0, 0, 0, 0, 0, false
        },
        {
            ConsumableProfileKind::SPotion,
            L"S.Potion",
            45, 0, 0, 0, 0, 0, 0, 0, false, 0, 15
        },
        {
            ConsumableProfileKind::HotCat,
            L"Hot Cat",
            0, 10, 0, 0, 0, 0, 0, 0, false, 500
        },
        {
            ConsumableProfileKind::XSoul,
            L"X Soul",
            50, 0, 0, 0, 0, 0, 0, 0, false
        },
        {
            ConsumableProfileKind::SanzuBean,
            L"Sanzu Bean",
            90, 0, 0, 0, 0, 0, 0, 0, false
        },
        {
            ConsumableProfileKind::MonsterCandy,
            L"Monster Candy",
            0, 0, 0, 0, 0, 0, 0, 0, false, 125
        },
        {
            ConsumableProfileKind::NiceCream,
            L"Nice Cream",
            0, 0, 0, 0, 0, 0, 0, 0, false, 500
        },
        {
            ConsumableProfileKind::LegendaryHero,
            L"Legendary Hero",
            0, 0, 0, 0, 0, 0, 0, 0, false, 1500
        },
        {
            ConsumableProfileKind::AstronautFood,
            L"Astronaut Food",
            0, 0, 0, 0, 0, 0, 0, 0, false, 150000, 0, 6
        },
        {
            ConsumableProfileKind::LancerCookie,
            L"Lancer Cookie",
            0, 0, 0, 0, 0, 0, 0, 0, false, 250000
        },
        {
            ConsumableProfileKind::DarkCandy,
            L"Dark Candy",
            0, 0, 0, 0, 0, 0, 0, 0, false, 500000
        }
    };

    const std::wstring upper = UpperAscii(sourceText);
    for (const auto& profile : profiles) {
        const std::wstring name = UpperAscii(profile.name);
        if (upper.find(name) != std::wstring::npos) {
            return &profile;
        }
    }

    // Accept the spelling used by the in-game recovery item list and OCR variants.
    const auto findByKind = [](ConsumableProfileKind kind)
        -> const ConsumableEffectProfile* {
        for (const auto& profile : profiles) {
            if (profile.kind == kind) return &profile;
        }
        return nullptr;
    };

    if (upper.find(L"MULITVERSAL SOUL OF BRAVERY") != std::wstring::npos) {
        return findByKind(ConsumableProfileKind::Bravery);
    }
    if (upper.find(L"PAPYRUS SPAGHETTI") != std::wstring::npos) {
        return findByKind(ConsumableProfileKind::PapyrusSpaghetti);
    }
    if (upper.find(L"BUTTERSCOTCH PIE") != std::wstring::npos) {
        return findByKind(ConsumableProfileKind::ButterscochPie);
    }
    return nullptr;
}

static std::wstring ConsumableEffectLabel(ConsumableProfileKind kind) {
    switch (kind) {
    case ConsumableProfileKind::Bravery:
        return L"HEAL 25% MAX + DAMAGE +10% / 15s";
    case ConsumableProfileKind::HelpFromVoid:
        return L"HEAL 31% MISSING + DAMAGE TAKEN -50% / 8s";
    case ConsumableProfileKind::RainingCloud:
        return L"HEAL 200% OVER 8s; DAMAGE HALVED DURING COOLDOWN";
    case ConsumableProfileKind::FlamingMoon:
        return L"COST 10% HP; HEAL 30% OVER 5s";
    case ConsumableProfileKind::FaceSteak:
        return L"HEAL 5,000 HP";
    case ConsumableProfileKind::PapyrusSpaghetti:
        return L"HEAL 40,000 HP; JUMP +4";
    case ConsumableProfileKind::ButterscochPie:
        return L"HEAL 50,000 HP";
    case ConsumableProfileKind::PopatoChisps:
        return L"HEAL 100,000 HP";
    case ConsumableProfileKind::TemmieFlakes:
        return L"HEAL 125,000 HP; JUMP +5";
    case ConsumableProfileKind::HeartDonut:
        return L"HEAL 700,000 HP";
    case ConsumableProfileKind::SoulOfKindness:
        return L"HEAL 15% MAX HP";
    case ConsumableProfileKind::SPotion:
        return L"HEAL 45% MAX HP; DAMAGE DEALT -15%";
    case ConsumableProfileKind::HotCat:
        return L"HEAL 500 + 10% MISSING HP";
    case ConsumableProfileKind::XSoul:
        return L"HEAL 50% MAX HP";
    case ConsumableProfileKind::SanzuBean:
        return L"HEAL 90% MAX HP";
    case ConsumableProfileKind::MonsterCandy:
        return L"HEAL 125 HP";
    case ConsumableProfileKind::NiceCream:
        return L"HEAL 500 HP";
    case ConsumableProfileKind::LegendaryHero:
        return L"HEAL 1,500 HP";
    case ConsumableProfileKind::AstronautFood:
        return L"HEAL 150,000 HP; JUMP +6";
    case ConsumableProfileKind::LancerCookie:
        return L"HEAL 250,000 HP";
    case ConsumableProfileKind::DarkCandy:
        return L"HEAL 500,000 HP";
    default:
        return L"EFFECT NOT VERIFIED";
    }
}

static bool IsHudOnlyText(const std::wstring& text) {
    return HasHudWord(text, L"HP") ||
        HasHudPhrase(text, L"HEALTH") ||
        HasHudWord(text, L"LV") ||
        HasHudPhrase(text, L"LEVEL") ||
        HasHudWord(text, L"TP") ||
        HasHudPhrase(text, L"COOLDOWN") ||
        HasHudPhrase(text, L"COOL DOWN") ||
        HasHudWord(text, L"BUFF") ||
        HasHudWord(text, L"BOOST") ||
        HasHudWord(text, L"KEYBINDS") ||
        HasHudWord(text, L"SETTINGS") ||
        HasHudWord(text, L"CLOSE") ||
        HasHudWord(text, L"BACK");
}

static const wchar_t* MatchKnownBossName(const std::wstring& text) {
    const std::wstring upper = UpperAscii(text);

    // Check multi-word names before their shorter components.
    if (HasHudPhrase(upper, L"STRONGY SANS")) return L"Strongy Sans";
    if (HasHudPhrase(upper, L"WATERCOOLER") ||
        HasHudPhrase(upper, L"WATER COOLER")) return L"Watercooler";
    if (HasHudPhrase(upper, L"VICABELL")) return L"Vicabell";
    if (HasHudPhrase(upper, L"BOB TEMMIE")) return L"Bob Temmie";
    if (HasHudPhrase(upper, L"OOF HEAD")) return L"OOF Head";
    if (HasHudPhrase(upper, L"GASTER X 10")) return L"Gaster X 10%";
    if (HasHudPhrase(upper, L"UNDYNE ULTRA")) return L"Undyne Ultra";
    if (HasHudPhrase(upper, L"SUS AMONGUS") ||
        HasHudPhrase(upper, L"SUS AMONG US")) return L"Sus Amongus";
    if (HasHudWord(upper, L"TEMMIE")) return L"Temmie";
    if (HasHudWord(upper, L"ENDO")) return L"Endo";
    return nullptr;
}

static bool IsKnownConsumableName(const std::wstring& text) {
    static const wchar_t* names[] = {
        L"MULTIVERSAL SOUL OF BRAVERY",
        L"MULTIVERSE SOUL OF BRAVERY",
        L"MULITVERSAL SOUL OF BRAVERY",
        L"HELP FROM THE VOID",
        L"RAINING CLOUD COOKIE",
        L"FLAMING MOON COOKIE",
        L"SOUL OF KINDNESS",
        L"SANZU BEAN",
        L"X SOUL",
        L"S.POTION",
        L"HOT CAT",
        L"HEART DONUT",
        L"FACE STEAK",
        L"BUTTERSCOTCH PIE",
        L"BUTTERSCOCH PIE",
        L"POPATO CHISPS",
        L"ASTRONAUT FOOD",
        L"LANCER COOKIE",
        L"DARK CANDY",
        L"PAPYRUS SPAGHETTI",
        L"PAPYRUS SPAGETTI",
        L"LEGENDARY HERO",
        L"NICE CREAM",
        L"MONSTER CANDY",
        L"TEMMIE FLAKES"
    };

    for (const auto* name : names) {
        if (HasHudPhrase(text, name)) return true;
    }
    return false;
}

static std::vector<ConsumableState> UpdateConsumableStates(
    const std::vector<OcrOverlayLine>& lines,
    const std::vector<ConsumableState>& previous
) {
    const ULONGLONG now = GetTickCount64();
    std::vector<ConsumableState> updated;
    updated.reserve(std::min<size_t>(previous.size() + lines.size(), 48));

    for (const auto& line : lines) {
        if (!IsKnownConsumableName(line.text)) continue;

        const auto* profile = FindConsumableEffectProfile(line.text);
        ConsumableState state{};
        state.kind = profile ? profile->kind : ConsumableProfileKind::Unknown;
        state.availability = line.redTextCandidate
            ? ConsumableAvailability::CooldownCandidate
            : ConsumableAvailability::ReadyCandidate;
        state.left = line.left;
        state.top = line.top;
        state.right = line.right;
        state.bottom = line.bottom;
        state.lastSeen = now;
        state.name = line.text;
        state.visibleThisScan = true;

        int bestDistance = INT_MAX;
        for (const auto& old : previous) {
            if (old.kind != state.kind ||
                UpperAscii(old.name) != UpperAscii(state.name) ||
                now - old.lastSeen > CONSUMABLE_STATE_TTL_MS) {
                continue;
            }

            const int oldX = (old.left + old.right) / 2;
            const int oldY = (old.top + old.bottom) / 2;
            const int newX = (state.left + state.right) / 2;
            const int newY = (state.top + state.bottom) / 2;
            const int dx = std::abs(oldX - newX);
            const int dy = std::abs(oldY - newY);
            if (dx > 120 || dy > 55) continue;

            const int distance = dx + dy * 2;
            if (distance < bestDistance) {
                bestDistance = distance;
                state.stableFrames =
                    old.availability == state.availability
                    ? std::min(old.stableFrames + 1, 99)
                    : 1;
            }
        }

        updated.push_back(std::move(state));
        if (updated.size() >= 32) break;
    }

    // Preserve the last known item states after the backpack closes or a
    // single OCR pass misses an item. Every state expires after five minutes.
    for (const auto& old : previous) {
        if (now - old.lastSeen > CONSUMABLE_STATE_TTL_MS) continue;

        bool replaced = false;
        for (const auto& current : updated) {
            if (current.kind == old.kind &&
                UpperAscii(current.name) == UpperAscii(old.name)) {
                replaced = true;
                break;
            }
        }

        if (!replaced && updated.size() < 32) {
            ConsumableState cached = old;
            cached.visibleThisScan = false;
            updated.push_back(std::move(cached));
        }
    }

    return updated;
}

enum class FoodPlanStatus : int {
    WaitingForPlayerHp = 0,
    WaitingForBossHp,
    PlayerHealthy,
    NoFreshReadyFood,
    HealingCandidate
};

struct FoodPlan {
    FoodPlanStatus status = FoodPlanStatus::WaitingForPlayerHp;
    int playerHpPercent = -1;
    uint64_t expectedHeal = 0;
    uint64_t missingHp = 0;
    bool healingOverTime = false;
    bool hasAttackTradeoff = false;
    std::wstring itemName;
    std::wstring effect;
};

static FoodPlan BuildFoodPlan(
    const std::vector<HudSignal>& signals,
    const std::vector<ConsumableState>& itemStates
) {
    FoodPlan plan{};
    const HudSignal* playerHp = nullptr;
    const HudSignal* bossHp = nullptr;
    const ULONGLONG now = GetTickCount64();
    constexpr ULONGLONG HUD_HP_FRESH_MS = 6000;

    // Only explicit, repeated, recent HP labels are allowed into the food planner.
    // A frozen OCR result must never authorize a combat recommendation.
    for (const auto& signal : signals) {
        if (signal.kind != HudSignalKind::Hp ||
            signal.stableFrames < 2 ||
            signal.lastSeen == 0 ||
            now - signal.lastSeen > HUD_HP_FRESH_MS ||
            !signal.hasSecondary ||
            signal.primary == 0 ||
            signal.secondary == 0 ||
            signal.primary > signal.secondary) {
            continue;
        }

        if (signal.hpSubject == HpSignalSubject::Player &&
            (!playerHp || signal.lastSeen > playerHp->lastSeen)) {
            playerHp = &signal;
        }
        else if (signal.hpSubject == HpSignalSubject::Boss &&
            (!bossHp || signal.lastSeen > bossHp->lastSeen)) {
            bossHp = &signal;
        }
    }

    if (!playerHp) {
        plan.status = FoodPlanStatus::WaitingForPlayerHp;
        return plan;
    }

    const uint64_t currentHp = playerHp->primary;
    const uint64_t maxHp = playerHp->secondary;
    plan.playerHpPercent = static_cast<int>(
        std::min<uint64_t>(100, (currentHp * 100) / maxHp)
    );
    plan.missingHp = maxHp - currentHp;

    // Never consume healing items just because the backpack is open.
    if (plan.playerHpPercent >= 85 || plan.missingHp == 0) {
        plan.status = FoodPlanStatus::PlayerHealthy;
        return plan;
    }

    // Only plan food use during a fight with an explicitly labelled boss HP bar.
    if (!bossHp || bossHp->primary == 0) {
        plan.status = FoodPlanStatus::WaitingForBossHp;
        return plan;
    }

    constexpr ULONGLONG FOOD_STATUS_FRESH_MS = 45000;
    double bestScore = -1.0;
    const ConsumableEffectProfile* bestProfile = nullptr;
    uint64_t bestExpectedHeal = 0;

    for (const auto& state : itemStates) {
        if (state.stableFrames < 2 ||
            state.availability != ConsumableAvailability::ReadyCandidate ||
            state.lastSeen == 0 ||
            now - state.lastSeen > FOOD_STATUS_FRESH_MS) {
            continue;
        }

        const auto* profile = FindConsumableEffectProfile(state.name);
        if (!profile) {
            continue;
        }

        const uint64_t fixedHeal = static_cast<uint64_t>(
            std::max(0, profile->healFixedAmount)
        );
        const uint64_t maxHpHeal =
            maxHp * static_cast<uint64_t>(std::max(0, profile->healMaxHpPercent)) / 100;
        const uint64_t missingHpHeal =
            plan.missingHp * static_cast<uint64_t>(std::max(0, profile->healMissingHpPercent)) / 100;
        const uint64_t expectedHeal = fixedHeal + maxHpHeal + missingHpHeal;

        if (expectedHeal == 0) {
            continue;
        }

        const uint64_t hpCost =
            maxHp * static_cast<uint64_t>(std::max(0, profile->hpCostPercent)) / 100;

        // Don't suggest an HP-sacrifice item if its cost could put the player
        // close to death before the healing-over-time finishes.
        if (hpCost > 0 &&
            currentHp <= hpCost + maxHp * 10 / 100) {
            continue;
        }

        const uint64_t usefulHeal = std::min(expectedHeal, plan.missingHp);
        const uint64_t overheal = expectedHeal - usefulHeal;
        const uint64_t damagePenalty =
            maxHp * static_cast<uint64_t>(std::max(0, profile->attackPenaltyPercent)) / 100;
        const uint64_t damageBuffBonus =
            maxHp * static_cast<uint64_t>(std::max(0, profile->attackBuffPercent)) / 200;
        const uint64_t defenseBonus =
            maxHp * static_cast<uint64_t>(std::max(0, profile->damageReductionPercent)) / 400;

        // Favor enough healing with less waste. Attack penalties matter, but
        // are discounted at critical HP because surviving takes priority.
        const double penaltyWeight = plan.playerHpPercent <= 20 ? 0.20 : 0.65;
        const double score =
            static_cast<double>(usefulHeal) -
            static_cast<double>(overheal) * 0.50 -
            static_cast<double>(damagePenalty) * penaltyWeight -
            static_cast<double>(hpCost) +
            static_cast<double>(damageBuffBonus + defenseBonus);

        if (score > bestScore) {
            bestScore = score;
            bestProfile = profile;
            bestExpectedHeal = expectedHeal;
        }
    }

    if (!bestProfile) {
        plan.status = FoodPlanStatus::NoFreshReadyFood;
        return plan;
    }

    plan.status = FoodPlanStatus::HealingCandidate;
    plan.expectedHeal = bestExpectedHeal;
    plan.healingOverTime = bestProfile->healOverTimeSeconds > 0;
    plan.hasAttackTradeoff =
        bestProfile->attackPenaltyPercent > 0 ||
        bestProfile->attackPenaltyWhileCooldown ||
        bestProfile->hpCostPercent > 0;
    plan.itemName = bestProfile->name;
    plan.effect = ConsumableEffectLabel(bestProfile->kind);
    return plan;
}

static std::wstring FoodPlanLabel(const FoodPlan& plan) {
    switch (plan.status) {
    case FoodPlanStatus::WaitingForPlayerHp:
        return L"FOOD PLAN ONLY: waiting for confirmed PLAYER HP";
    case FoodPlanStatus::WaitingForBossHp:
        return L"FOOD PLAN ONLY: waiting for confirmed BOSS HP";
    case FoodPlanStatus::PlayerHealthy:
        return L"FOOD PLAN ONLY: player HP is healthy; save healing items";
    case FoodPlanStatus::NoFreshReadyFood:
        return L"FOOD PLAN ONLY: no fresh, stable ready-item candidate";
    case FoodPlanStatus::HealingCandidate:
        break;
    }

    std::wstring label = L"FOOD PLAN ONLY: ";
    label += plan.itemName;
    label += L" | player ";
    label += std::to_wstring(plan.playerHpPercent);
    label += L"% HP | est. heal ";
    label += std::to_wstring(plan.expectedHeal);
    if (plan.healingOverTime) label += L" over time";
    if (plan.hasAttackTradeoff) label += L" | trade-off";
    return label;
}

static const ConsumableState* FindConsumableStateForLine(
    const OcrOverlayLine& line,
    const std::vector<ConsumableState>& states
) {
    for (const auto& state : states) {
        if (state.visibleThisScan &&
            UpperAscii(state.name) == UpperAscii(line.text) &&
            state.left == line.left &&
            state.top == line.top &&
            state.right == line.right &&
            state.bottom == line.bottom) {
            return &state;
        }
    }
    return nullptr;
}

static std::wstring ConsumableStateLabel(const ConsumableState& state) {
    std::wstring label;
    switch (state.availability) {
    case ConsumableAvailability::ReadyCandidate:
        label = L"ITEM READY?";
        break;
    case ConsumableAvailability::CooldownCandidate:
        label = L"ITEM COOLDOWN?";
        break;
    default:
        label = L"ITEM STATUS?";
        break;
    }
    label += state.stableFrames >= 2 ? L" [stable]" : L" [new]";
    return label;
}

static std::vector<uint64_t> ExtractHudNumbers(const std::wstring& text) {
    std::vector<uint64_t> values;

    for (size_t i = 0; i < text.size();) {
        if (text[i] < L'0' || text[i] > L'9') {
            ++i;
            continue;
        }

        uint64_t value = 0;
        bool overflow = false;

        while (i < text.size()) {
            const wchar_t ch = text[i];
            if (ch >= L'0' && ch <= L'9') {
                const uint64_t digit = static_cast<uint64_t>(ch - L'0');
                if (value > (UINT64_MAX - digit) / 10) {
                    overflow = true;
                }
                else if (!overflow) {
                    value = value * 10 + digit;
                }
                ++i;
                continue;
            }

            // Ignore conventional thousands separators, but leave decimal
            // points and other punctuation as token boundaries.
            if (ch == L',' && i + 1 < text.size() &&
                text[i + 1] >= L'0' && text[i + 1] <= L'9') {
                ++i;
                continue;
            }
            break;
        }

        if (!overflow) {
            values.push_back(value);
        }
    }

    return values;
}

static bool IsLoadoutMenuHeading(const std::wstring& text) {
    const std::wstring upper = UpperAscii(text);
    return HasHudWordOrPlural(upper, L"LOADOUT") ||
        HasHudPhrase(upper, L"ITEM SET") ||
        HasHudPhrase(upper, L"ARMOR SET") ||
        HasHudPhrase(upper, L"ARMOUR SET");
}

static std::vector<LoadoutRow> ParseLoadoutRows(
    const std::vector<OcrOverlayLine>& lines,
    const LoadoutSnapshot& previous,
    bool& menuVisible
) {
    menuVisible = false;
    for (const auto& line : lines) {
        if (IsLoadoutMenuHeading(line.text)) {
            menuVisible = true;
            break;
        }
    }

    std::vector<LoadoutRow> rows;
    if (!menuVisible) {
        return rows;
    }

    rows.reserve(std::min<size_t>(lines.size(), 36));

    for (const auto& line : lines) {
        const std::wstring upper = UpperAscii(line.text);
        LoadoutRow row{};
        bool recognized = true;

        if (HasHudWordOrPlural(upper, L"LOADOUT")) {
            row.kind = LoadoutRowKind::MenuTitle;
        }
        else if (HasHudPhrase(upper, L"ITEM SET")) {
            row.kind = LoadoutRowKind::ItemSetSection;
        }
        else if (HasHudPhrase(upper, L"ARMOR SET") ||
            HasHudPhrase(upper, L"ARMOUR SET")) {
            row.kind = LoadoutRowKind::ArmorSetSection;
        }
        else if (HasHudWordOrPlural(upper, L"WEAPON")) {
            row.kind = (upper.size() > 14 || upper.find(L':') != std::wstring::npos)
                ? LoadoutRowKind::WeaponEntryCandidate
                : LoadoutRowKind::WeaponSection;
        }
        else if (HasHudWordOrPlural(upper, L"ARMOR") ||
            HasHudWordOrPlural(upper, L"ARMOUR")) {
            row.kind = (upper.size() > 14 || upper.find(L':') != std::wstring::npos)
                ? LoadoutRowKind::ArmorEntryCandidate
                : LoadoutRowKind::ArmorSection;
        }
        else if (HasNumberedHudLabel(upper, L"SET", 5) ||
            HasNumberedHudLabel(upper, L"SLOT", 5)) {
            row.kind = LoadoutRowKind::SetSelector;
            const auto numbers = ExtractHudNumbers(line.text);
            if (!numbers.empty()) {
                row.setNumber = static_cast<int>(numbers.front());
            }
        }
        else if (HasHudWord(upper, L"EQUIPPED") ||
            HasHudWord(upper, L"ACTIVE") ||
            HasHudWord(upper, L"SELECTED")) {
            row.kind = LoadoutRowKind::EquippedMarker;
        }
        else if (HasHudWord(upper, L"EMPTY") ||
            HasHudWord(upper, L"NONE")) {
            row.kind = LoadoutRowKind::EmptyMarker;
        }
        else if (IsHudOnlyText(upper)) {
            recognized = false;
        }
        else if (HasHudWord(upper, L"MENU") ||
            HasHudWord(upper, L"INVENTORY") ||
            HasHudWord(upper, L"BACKPACK")) {
            recognized = false;
        }
        else {
            // Do not assume every OCR string is an item name. It remains a
            // candidate and is associated with a section only by proximity.
            row.kind = LoadoutRowKind::UnknownEntryCandidate;
        }

        if (!recognized) {
            continue;
        }

        if (row.kind == LoadoutRowKind::ItemSetSection ||
            row.kind == LoadoutRowKind::ArmorSetSection) {
            const auto numbers = ExtractHudNumbers(line.text);
            const uint64_t maxSet = row.kind == LoadoutRowKind::ArmorSetSection ? 2 : 5;
            if (!numbers.empty() && numbers.front() >= 1 && numbers.front() <= maxSet) {
                row.setNumber = static_cast<int>(numbers.front());
            }
        }

        row.activeCandidate =
            HasHudWord(upper, L"ACTIVE") ||
            HasHudWord(upper, L"SELECTED") ||
            HasHudWord(upper, L"EQUIPPED");

        row.left = line.left;
        row.top = line.top;
        row.right = line.right;
        row.bottom = line.bottom;
        row.lastSeen = GetTickCount64();
        row.text = line.text;
        rows.push_back(std::move(row));

        if (rows.size() >= 36) {
            break;
        }
    }

    // Associate plain text rows with the closest section heading above them,
    // constrained to a nearby screen column to avoid cross-column guessing.
    for (auto& row : rows) {
        if (row.kind != LoadoutRowKind::UnknownEntryCandidate) {
            continue;
        }

        const int rowCenterX = (row.left + row.right) / 2;
        int bestScore = INT_MAX;
        LoadoutRowKind bestKind = LoadoutRowKind::UnknownEntryCandidate;

        for (const auto& section : rows) {
            if (section.kind != LoadoutRowKind::WeaponSection &&
                section.kind != LoadoutRowKind::ArmorSection) {
                continue;
            }

            const int sectionCenterX = (section.left + section.right) / 2;
            const int dx = std::abs(rowCenterX - sectionCenterX);
            const int dy = row.top - section.bottom;

            if (dx > 260 || dy < -12 || dy > 190) {
                continue;
            }

            const int score = dy + dx / 3;
            if (score < bestScore) {
                bestScore = score;
                bestKind = section.kind == LoadoutRowKind::WeaponSection
                    ? LoadoutRowKind::WeaponEntryCandidate
                    : LoadoutRowKind::ArmorEntryCandidate;
            }
        }

        row.kind = bestKind;
    }

    // Some menu layouts render ACTIVE / SELECTED / EQUIPPED in a separate
    // OCR box beside the numbered set. Associate it only with the nearest
    // numbered selector on the same visual row; never infer from order alone.
    for (const auto& marker : rows) {
        if (marker.kind != LoadoutRowKind::EquippedMarker) {
            continue;
        }

        const int markerCenterX = (marker.left + marker.right) / 2;
        const int markerCenterY = (marker.top + marker.bottom) / 2;
        int bestScore = INT_MAX;
        size_t bestIndex = rows.size();

        for (size_t i = 0; i < rows.size(); ++i) {
            const auto& candidate = rows[i];
            const bool numberedSet =
                (candidate.kind == LoadoutRowKind::SetSelector ||
                 candidate.kind == LoadoutRowKind::ItemSetSection ||
                 candidate.kind == LoadoutRowKind::ArmorSetSection) &&
                candidate.setNumber >= 1;
            if (!numberedSet) {
                continue;
            }

            const int candidateCenterX = (candidate.left + candidate.right) / 2;
            const int candidateCenterY = (candidate.top + candidate.bottom) / 2;
            const int dx = std::abs(candidateCenterX - markerCenterX);
            const int dy = std::abs(candidateCenterY - markerCenterY);

            // Markers are expected on the same row / just beside a selector.
            if (dx > 300 || dy > 48) {
                continue;
            }

            const int score = dx + dy * 3;
            if (score < bestScore) {
                bestScore = score;
                bestIndex = i;
            }
        }

        if (bestIndex < rows.size()) {
            rows[bestIndex].activeCandidate = true;
        }
    }

    // A row is stable only when the same text and category reappear near the
    // same location. This prevents a transient OCR misread becoming a profile.
    for (auto& row : rows) {
        for (const auto& old : previous.rows) {
            if (old.kind != row.kind ||
                old.activeCandidate != row.activeCandidate ||
                UpperAscii(old.text) != UpperAscii(row.text) ||
                GetTickCount64() - old.lastSeen > 5000) {
                continue;
            }

            const int oldX = (old.left + old.right) / 2;
            const int oldY = (old.top + old.bottom) / 2;
            const int newX = (row.left + row.right) / 2;
            const int newY = (row.top + row.bottom) / 2;

            if (std::abs(oldX - newX) <= 90 &&
                std::abs(oldY - newY) <= 45) {
                row.stableFrames = std::min(old.stableFrames + 1, 99);
                break;
            }
        }
    }

    return rows;
}

static COLORREF LoadoutRowColor(LoadoutRowKind kind, bool activeCandidate = false) {
    if (activeCandidate) {
        return RGB(100, 235, 140);
    }
    switch (kind) {
    case LoadoutRowKind::MenuTitle: return RGB(205, 175, 255);
    case LoadoutRowKind::WeaponSection: return RGB(95, 190, 255);
    case LoadoutRowKind::ArmorSection: return RGB(255, 170, 115);
    case LoadoutRowKind::ItemSetSection: return RGB(160, 205, 255);
    case LoadoutRowKind::ArmorSetSection: return RGB(255, 190, 145);
    case LoadoutRowKind::SetSelector: return RGB(200, 165, 255);
    case LoadoutRowKind::EquippedMarker: return RGB(100, 235, 140);
    case LoadoutRowKind::EmptyMarker: return RGB(165, 165, 165);
    case LoadoutRowKind::WeaponEntryCandidate: return RGB(100, 195, 255);
    case LoadoutRowKind::ArmorEntryCandidate: return RGB(255, 180, 125);
    default: return RGB(235, 220, 125);
    }
}

static std::wstring LoadoutRowLabel(const LoadoutRow& row) {
    const wchar_t* label = L"MENU TEXT?";
    switch (row.kind) {
    case LoadoutRowKind::MenuTitle: label = L"LOADOUT"; break;
    case LoadoutRowKind::WeaponSection: label = L"WEAPON SECTION"; break;
    case LoadoutRowKind::ArmorSection: label = L"ARMOR SECTION"; break;
    case LoadoutRowKind::ItemSetSection: label = L"ITEM SET"; break;
    case LoadoutRowKind::ArmorSetSection: label = L"ARMOR SET"; break;
    case LoadoutRowKind::SetSelector: label = L"SET SELECTOR"; break;
    case LoadoutRowKind::EquippedMarker: label = L"ACTIVE MARKER"; break;
    case LoadoutRowKind::EmptyMarker: label = L"EMPTY MARKER"; break;
    case LoadoutRowKind::WeaponEntryCandidate: label = L"WEAPON ITEM?"; break;
    case LoadoutRowKind::ArmorEntryCandidate: label = L"ARMOR ITEM?"; break;
    }
    std::wstring result(label);
    if (row.setNumber > 0) {
        result += L" #";
        result += std::to_wstring(row.setNumber);
    }
    if (row.activeCandidate) {
        result += L" [ACTIVE?]";
    }
    if (row.stableFrames >= 2) {
        result += L" [stable]";
    }
    return result;
}

static bool IsKnownKeyToken(const std::wstring& token) {
    if (token.size() == 1) {
        const wchar_t ch = token[0];
        return (ch >= L'A' && ch <= L'Z') ||
            (ch >= L'0' && ch <= L'9');
    }

    if (token.size() >= 2 && token[0] == L'F') {
        int value = 0;
        for (size_t i = 1; i < token.size(); ++i) {
            if (token[i] < L'0' || token[i] > L'9') return false;
            value = value * 10 + static_cast<int>(token[i] - L'0');
        }
        return value >= 1 && value <= 12;
    }

    static const wchar_t* namedKeys[] = {
        L"SPACE", L"SPACEBAR", L"SHIFT", L"CTRL", L"CONTROL", L"ALT",
        L"LEFT SHIFT", L"RIGHT SHIFT", L"LEFT CTRL", L"RIGHT CTRL",
        L"LEFT CONTROL", L"RIGHT CONTROL", L"LEFT ALT", L"RIGHT ALT",
        L"TAB", L"ENTER", L"RETURN", L"ESC", L"ESCAPE",
        L"BACKSPACE", L"DELETE", L"INSERT", L"HOME", L"END",
        L"PAGEUP", L"PAGEDOWN", L"UP", L"DOWN", L"LEFT", L"RIGHT",
        L"MOUSE1", L"MOUSE2", L"LMB", L"RMB", L"CAPSLOCK"
    };
    for (const auto* key : namedKeys) {
        if (token == key) return true;
    }
    return false;
}

static std::wstring ExtractTrailingKeyToken(const std::wstring& source) {
    const std::wstring upper = UpperAscii(source);
    std::vector<std::wstring> tokens;
    std::wstring current;

    for (const wchar_t ch : upper) {
        const bool alphaNumeric =
            (ch >= L'A' && ch <= L'Z') || (ch >= L'0' && ch <= L'9');
        if (alphaNumeric) {
            current.push_back(ch);
        }
        else if (!current.empty()) {
            tokens.push_back(current);
            current.clear();
        }
    }
    if (!current.empty()) tokens.push_back(current);

    if (tokens.empty()) return L"";

    std::wstring key = tokens.back();
    if (tokens.size() >= 2 &&
        (tokens[tokens.size() - 2] == L"LEFT" ||
         tokens[tokens.size() - 2] == L"RIGHT") &&
        (key == L"SHIFT" || key == L"CTRL" ||
         key == L"CONTROL" || key == L"ALT")) {
        key = tokens[tokens.size() - 2] + L" " + key;
    }

    if (!IsKnownKeyToken(key)) return L"";
    return key;
}

static std::wstring ExtractStandaloneKeyToken(const std::wstring& source) {
    const std::wstring key = ExtractTrailingKeyToken(source);
    if (key.empty()) return L"";

    std::wstring compactSource;
    const std::wstring upper = UpperAscii(source);
    for (const wchar_t ch : upper) {
        if (ch != L' ' && ch != L'\t' && ch != L':' &&
            ch != L'-' && ch != L'_' && ch != L'[' &&
            ch != L']' && ch != L'(' && ch != L')') {
            compactSource.push_back(ch);
        }
    }

    std::wstring compactKey;
    for (const wchar_t ch : key) {
        if (ch != L' ') compactKey.push_back(ch);
    }
    return compactSource == compactKey ? key : L"";
}

static KeybindSnapshot ParseKeybindSnapshot(
    const std::vector<OcrOverlayLine>& lines,
    const KeybindSnapshot& previous
) {
    KeybindSnapshot snapshot{};
    const ULONGLONG now = GetTickCount64();
    for (const auto& line : lines) {
        const std::wstring upper = UpperAscii(line.text);
        if (HasHudPhrase(upper, L"KEYBINDS") ||
            HasHudPhrase(upper, L"KEY BINDS") ||
            HasHudPhrase(upper, L"KEYBIND")) {
            snapshot.visible = true;
            break;
        }
    }

    if (!snapshot.visible) {
        // Keep the last known bindings after the menu closes. The combat
        // controller may use them only while this cache remains fresh.
        if (previous.lastSeen != 0 &&
            now - previous.lastSeen <= KEYBIND_CACHE_TTL_MS) {
            snapshot.lastSeen = previous.lastSeen;
            snapshot.bindings = previous.bindings;
        }
        return snapshot;
    }

    snapshot.lastSeen = now;
    snapshot.bindings.reserve(std::min<size_t>(lines.size(), 24));

    for (const auto& line : lines) {
        const std::wstring upper = UpperAscii(line.text);
        KeybindActionKind kind{};
        bool actionRecognized = true;

        if (HasHudWord(upper, L"FOOD") ||
            HasHudWord(upper, L"CONSUMABLE")) {
            kind = KeybindActionKind::Food;
        }
        else if (HasHudWord(upper, L"SPECIAL")) {
            kind = KeybindActionKind::Special;
        }
        else if (HasHudWord(upper, L"SKILL") ||
            HasHudWord(upper, L"ABILITY")) {
            kind = KeybindActionKind::Skill;
        }
        else if (HasHudWord(upper, L"ITEM")) {
            kind = KeybindActionKind::Item;
        }
        else if (HasHudWord(upper, L"WEAPON") ||
            HasHudWord(upper, L"ATTACK")) {
            kind = KeybindActionKind::Attack;
        }
        else {
            actionRecognized = false;
        }

        if (!actionRecognized) continue;

        std::wstring key = ExtractTrailingKeyToken(line.text);

        // Some menu layouts render the action label and key button as two
        // separate OCR boxes. Pair only a standalone key token on the same
        // visual row and to the right of the action label.
        if (key.empty()) {
            const int actionCenterX = (line.left + line.right) / 2;
            const int actionCenterY = (line.top + line.bottom) / 2;
            int bestScore = INT_MAX;

            for (const auto& candidateLine : lines) {
                if (&candidateLine == &line) continue;
                const std::wstring candidateKey =
                    ExtractStandaloneKeyToken(candidateLine.text);
                if (candidateKey.empty()) continue;

                const int keyCenterX =
                    (candidateLine.left + candidateLine.right) / 2;
                const int keyCenterY =
                    (candidateLine.top + candidateLine.bottom) / 2;
                const int dx = keyCenterX - actionCenterX;
                const int dy = std::abs(keyCenterY - actionCenterY);

                if (dx < -12 || dx > 500 || dy > 30) continue;

                const int score = dy * 10 + dx / 4;
                if (score < bestScore) {
                    bestScore = score;
                    key = candidateKey;
                }
            }
        }

        const bool explicitlyUnbound =
            HasHudWord(upper, L"NONE") ||
            HasHudWord(upper, L"UNBOUND") ||
            HasHudWord(upper, L"UNASSIGNED") ||
            HasHudWord(upper, L"DISABLED");

        if (key.empty() && !explicitlyUnbound) continue;

        KeybindBinding binding{};
        binding.kind = kind;
        binding.left = line.left;
        binding.top = line.top;
        binding.right = line.right;
        binding.bottom = line.bottom;
        binding.lastSeen = snapshot.lastSeen;
        binding.key = key;
        binding.sourceText = line.text;
        binding.explicitUnbound = explicitlyUnbound;

        for (const auto& old : previous.bindings) {
            if (old.kind != binding.kind || old.key != binding.key ||
                old.explicitUnbound != binding.explicitUnbound ||
                UpperAscii(old.sourceText) != UpperAscii(binding.sourceText) ||
                snapshot.lastSeen - old.lastSeen > 5000) {
                continue;
            }

            const int oldX = (old.left + old.right) / 2;
            const int oldY = (old.top + old.bottom) / 2;
            const int newX = (binding.left + binding.right) / 2;
            const int newY = (binding.top + binding.bottom) / 2;
            if (std::abs(oldX - newX) <= 90 &&
                std::abs(oldY - newY) <= 45) {
                binding.stableFrames = std::min(old.stableFrames + 1, 99);
                break;
            }
        }

        snapshot.bindings.push_back(std::move(binding));
        if (snapshot.bindings.size() >= 24) break;
    }

    // OCR can miss one row on a particular frame. Preserve prior entries for
    // action categories that were not visible in this scan, but let a newly
    // read category replace its old values.
    if (previous.lastSeen != 0 &&
        now - previous.lastSeen <= KEYBIND_CACHE_TTL_MS) {
        const KeybindActionKind kinds[] = {
            KeybindActionKind::Skill,
            KeybindActionKind::Special,
            KeybindActionKind::Food,
            KeybindActionKind::Item,
            KeybindActionKind::Attack
        };
        for (const auto kind : kinds) {
            const bool foundCurrent = std::any_of(
                snapshot.bindings.begin(), snapshot.bindings.end(),
                [kind](const KeybindBinding& item) { return item.kind == kind; }
            );
            if (!foundCurrent) {
                for (const auto& old : previous.bindings) {
                    if (old.kind == kind &&
                        now - old.lastSeen <= KEYBIND_CACHE_TTL_MS) {
                        snapshot.bindings.push_back(old);
                    }
                }
            }
        }
    }

    return snapshot;
}

static const KeybindBinding* FindKeybindForLine(
    const OcrOverlayLine& line,
    const std::vector<KeybindBinding>& bindings
) {
    for (const auto& binding : bindings) {
        if (binding.left == line.left && binding.top == line.top &&
            binding.right == line.right && binding.bottom == line.bottom &&
            UpperAscii(binding.sourceText) == UpperAscii(line.text)) {
            return &binding;
        }
    }
    return nullptr;
}

static std::wstring KeybindLabel(const KeybindBinding& binding) {
    const wchar_t* action = L"KEY";
    switch (binding.kind) {
    case KeybindActionKind::Skill: action = L"SKILL KEY"; break;
    case KeybindActionKind::Special: action = L"SPECIAL KEY"; break;
    case KeybindActionKind::Food: action = L"FOOD KEY"; break;
    case KeybindActionKind::Item: action = L"ITEM KEY"; break;
    case KeybindActionKind::Attack: action = L"ATTACK KEY"; break;
    }
    std::wstring result(action);
    result += L" = ";
    result += binding.explicitUnbound ? L"UNBOUND" : binding.key;
    if (binding.stableFrames >= 2) result += L" [stable]";
    return result;
}

static const LoadoutRow* FindLoadoutRowForLine(
    const OcrOverlayLine& line,
    const std::vector<LoadoutRow>& rows
) {
    for (const auto& row : rows) {
        if (row.left == line.left && row.top == line.top &&
            row.right == line.right && row.bottom == line.bottom &&
            UpperAscii(row.text) == UpperAscii(line.text)) {
            return &row;
        }
    }
    return nullptr;
}

static std::vector<HudSignal> ParseHudSignals(
    const std::vector<OcrOverlayLine>& lines,
    const std::vector<HudSignal>& previous
) {
    std::vector<HudSignal> parsed;
    const ULONGLONG now = GetTickCount64();

    for (const auto& line : lines) {
        const std::wstring upper = UpperAscii(line.text);
        const wchar_t* matchedBossName = MatchKnownBossName(upper);
        HudSignalKind kind{};
        bool recognized = false;

        if (HasHudWord(upper, L"HP") || upper.find(L"HEALTH") != std::wstring::npos) {
            kind = HudSignalKind::Hp;
            recognized = true;
        }
        else if (HasHudWord(upper, L"LV") || upper.find(L"LEVEL") != std::wstring::npos) {
            kind = HudSignalKind::Level;
            recognized = true;
        }
        else if (HasHudWord(upper, L"TP")) {
            kind = HudSignalKind::Tp;
            recognized = true;
        }
        else if (upper.find(L"COOLDOWN") != std::wstring::npos ||
            upper.find(L"COOL DOWN") != std::wstring::npos) {
            kind = HudSignalKind::Cooldown;
            recognized = true;
        }
        else if (IsKnownConsumableName(upper) && line.redTextCandidate) {
            kind = HudSignalKind::Cooldown;
            recognized = true;
        }
        else if (HasHudWord(upper, L"BUFF") || HasHudWord(upper, L"BOOST")) {
            kind = HudSignalKind::Buff;
            recognized = true;
        }
        else if (IsKnownConsumableName(upper)) {
            kind = HudSignalKind::Consumable;
            recognized = true;
        }
        else if (HasHudWordOrPlural(upper, L"LOADOUT")) {
            kind = HudSignalKind::Loadout;
            recognized = true;
        }
        else if (HasHudPhrase(upper, L"ITEM SET")) {
            kind = HudSignalKind::ItemSet;
            recognized = true;
        }
        else if (HasHudPhrase(upper, L"ARMOR SET") ||
            HasHudPhrase(upper, L"ARMOUR SET")) {
            kind = HudSignalKind::ArmorSet;
            recognized = true;
        }
        else if (HasNumberedHudLabel(upper, L"SET", 5) ||
            HasNumberedHudLabel(upper, L"SLOT", 5)) {
            kind = HudSignalKind::LoadoutSlot;
            recognized = true;
        }
        else if (HasHudWordOrPlural(upper, L"WEAPON")) {
            kind = HudSignalKind::WeaponSlot;
            recognized = true;
        }
        else if (HasHudWordOrPlural(upper, L"ARMOR") || HasHudWordOrPlural(upper, L"ARMOUR")) {
            kind = HudSignalKind::ArmorSlot;
            recognized = true;
        }
        else if (HasHudWord(upper, L"EQUIPPED") || HasHudWord(upper, L"ACTIVE")) {
            kind = HudSignalKind::Equipped;
            recognized = true;
        }
        else if (HasHudWord(upper, L"EMPTY")) {
            kind = HudSignalKind::EmptySlot;
            recognized = true;
        }
        else if (matchedBossName) {
            kind = HudSignalKind::BossName;
            recognized = true;
        }

        if (!recognized) {
            continue;
        }

        const auto numbers = ExtractHudNumbers(line.text);
        if (numbers.empty() &&
            kind != HudSignalKind::Buff &&
            kind != HudSignalKind::Consumable &&
            kind != HudSignalKind::Loadout &&
            kind != HudSignalKind::ItemSet &&
            kind != HudSignalKind::ArmorSet &&
            kind != HudSignalKind::LoadoutSlot &&
            kind != HudSignalKind::WeaponSlot &&
            kind != HudSignalKind::ArmorSlot &&
            kind != HudSignalKind::Equipped &&
            kind != HudSignalKind::EmptySlot &&
            kind != HudSignalKind::BossName &&
            !(kind == HudSignalKind::Cooldown && line.redTextCandidate)) {
            continue;
        }

        HudSignal signal{};
        signal.kind = kind;
        signal.left = line.left;
        signal.top = line.top;
        signal.right = line.right;
        signal.bottom = line.bottom;
        signal.lastSeen = now;
        signal.sourceText = line.text;
        if (matchedBossName) {
            signal.bossName = matchedBossName;
        }
        if (kind == HudSignalKind::Hp) {
            if (HasHudWord(upper, L"PLAYER") ||
                HasHudPhrase(upper, L"YOUR HP") ||
                HasHudPhrase(upper, L"YOUR HEALTH")) {
                signal.hpSubject = HpSignalSubject::Player;
            }
            else if (HasHudWord(upper, L"BOSS") ||
                HasHudWord(upper, L"ENEMY") ||
                matchedBossName) {
                signal.hpSubject = HpSignalSubject::Boss;
            }
        }
        if (IsKnownConsumableName(line.text)) {
            const auto* profile = FindConsumableEffectProfile(line.text);
            if (profile) {
                signal.consumableProfile = profile->kind;
            }
        }
        signal.inferredCooldownByColor =
            kind == HudSignalKind::Cooldown && line.redTextCandidate;

        if (!numbers.empty()) {
            signal.primary = numbers[0];
        }
        if (numbers.size() > 1) {
            signal.secondary = numbers[1];
            signal.hasSecondary = true;
        }

        // Stability means the same kind of signal appeared near the same
        // screen location in consecutive OCR results; the value may change.
        for (const auto& old : previous) {
            if (old.kind != signal.kind ||
                (signal.kind == HudSignalKind::Hp &&
                 signal.hpSubject != HpSignalSubject::Unknown &&
                 old.hpSubject != signal.hpSubject) ||
                ((signal.kind == HudSignalKind::BossName ||
                  (signal.kind == HudSignalKind::Hp && !signal.bossName.empty())) &&
                 old.bossName != signal.bossName) ||
                now - old.lastSeen > 5000) {
                continue;
            }
            const int oldCenterX = (old.left + old.right) / 2;
            const int oldCenterY = (old.top + old.bottom) / 2;
            const int newCenterX = (signal.left + signal.right) / 2;
            const int newCenterY = (signal.top + signal.bottom) / 2;
            if (std::abs(oldCenterX - newCenterX) <= 100 &&
                std::abs(oldCenterY - newCenterY) <= 45) {
                signal.stableFrames = std::min(old.stableFrames + 1, 99);
                break;
            }
        }

        parsed.push_back(std::move(signal));
        if (parsed.size() >= 32) {
            break;
        }
    }

    // If the title and HP are separate OCR rows, associate an HP row only
    // with a repeated known boss title directly above/near that bar.
    for (auto& hp : parsed) {
        if (hp.kind != HudSignalKind::Hp ||
            hp.hpSubject != HpSignalSubject::Unknown ||
            hp.stableFrames < 2) {
            continue;
        }

        const int hpCenterX = (hp.left + hp.right) / 2;
        const int hpCenterY = (hp.top + hp.bottom) / 2;
        int bestScore = INT_MAX;
        const HudSignal* bestBossName = nullptr;

        for (const auto& boss : parsed) {
            if (boss.kind != HudSignalKind::BossName ||
                boss.stableFrames < 3 ||
                boss.bossName.empty()) {
                continue;
            }

            const int bossCenterX = (boss.left + boss.right) / 2;
            const int bossCenterY = (boss.top + boss.bottom) / 2;
            const int dx = std::abs(hpCenterX - bossCenterX);
            const int dy = hpCenterY - bossCenterY;

            if (dx > 260 || dy < -35 || dy > 170) {
                continue;
            }

            const int score = dx + dy * 2;
            if (score < bestScore) {
                bestScore = score;
                bestBossName = &boss;
            }
        }

        if (bestBossName) {
            hp.hpSubject = HpSignalSubject::Boss;
            hp.bossName = bestBossName->bossName;
        }
    }

    return parsed;
}

static const HudSignal* FindHudSignalForLine(
    const OcrOverlayLine& line,
    const std::vector<HudSignal>& signals
) {
    for (const auto& signal : signals) {
        if (signal.left == line.left && signal.top == line.top &&
            signal.right == line.right && signal.bottom == line.bottom) {
            return &signal;
        }
    }
    return nullptr;
}

static COLORREF HudSignalColor(HudSignalKind kind) {
    switch (kind) {
    case HudSignalKind::Hp: return RGB(255, 105, 105);
    case HudSignalKind::Level: return RGB(90, 210, 255);
    case HudSignalKind::Tp: return RGB(210, 145, 255);
    case HudSignalKind::Cooldown: return RGB(255, 185, 75);
    case HudSignalKind::Buff: return RGB(100, 235, 145);
    case HudSignalKind::Consumable: return RGB(110, 235, 210);
    case HudSignalKind::Loadout: return RGB(190, 160, 255);
    case HudSignalKind::ItemSet: return RGB(150, 190, 255);
    case HudSignalKind::ArmorSet: return RGB(255, 170, 110);
    case HudSignalKind::LoadoutSlot: return RGB(180, 145, 255);
    case HudSignalKind::WeaponSlot: return RGB(110, 190, 255);
    case HudSignalKind::ArmorSlot: return RGB(255, 175, 115);
    case HudSignalKind::Equipped: return RGB(110, 240, 140);
    case HudSignalKind::EmptySlot: return RGB(170, 170, 170);
    case HudSignalKind::BossName: return RGB(245, 120, 230);
    default: return RGB(255, 190, 40);
    }
}

static std::wstring HudSignalLabel(const HudSignal& signal) {
    const wchar_t* name = L"HUD?";
    switch (signal.kind) {
    case HudSignalKind::Hp:
        switch (signal.hpSubject) {
        case HpSignalSubject::Player: name = L"PLAYER HP?"; break;
        case HpSignalSubject::Boss: name = L"BOSS HP?"; break;
        default: name = L"HP UNKNOWN"; break;
        }
        break;
    case HudSignalKind::Level: name = L"LEVEL"; break;
    case HudSignalKind::Tp: name = L"TP"; break;
    case HudSignalKind::Cooldown:
        name = signal.inferredCooldownByColor
            ? L"COOLDOWN? RED ITEM TEXT"
            : L"COOLDOWN";
        break;
    case HudSignalKind::Buff: name = L"BUFF TEXT"; break;
    case HudSignalKind::Consumable: name = L"FOOD / ITEM"; break;
    case HudSignalKind::Loadout: name = L"LOADOUT MENU"; break;
    case HudSignalKind::ItemSet: name = L"ITEM SET"; break;
    case HudSignalKind::ArmorSet: name = L"ARMOR SET"; break;
    case HudSignalKind::LoadoutSlot: name = L"LOADOUT SLOT"; break;
    case HudSignalKind::WeaponSlot: name = L"WEAPON"; break;
    case HudSignalKind::ArmorSlot: name = L"ARMOR"; break;
    case HudSignalKind::Equipped: name = L"EQUIPPED"; break;
    case HudSignalKind::EmptySlot: name = L"EMPTY SLOT"; break;
    case HudSignalKind::BossName: name = L"BOSS NAME?"; break;
    }

    std::wstring label(name);
    if (signal.kind == HudSignalKind::BossName && !signal.bossName.empty()) {
        label += L" ";
        label += signal.bossName;
        label += signal.stableFrames >= 3 ? L" [stable]" : L" [candidate]";
    }
    else if (signal.kind == HudSignalKind::Hp &&
        signal.hpSubject == HpSignalSubject::Boss &&
        !signal.bossName.empty()) {
        label += L" [";
        label += signal.bossName;
        label += L"]";
    }
    const bool hasNumericValue =
        signal.kind == HudSignalKind::Hp ||
        signal.kind == HudSignalKind::Level ||
        signal.kind == HudSignalKind::Tp ||
        signal.kind == HudSignalKind::Cooldown ||
        signal.kind == HudSignalKind::LoadoutSlot ||
        signal.kind == HudSignalKind::ItemSet ||
        signal.kind == HudSignalKind::ArmorSet;
    if (hasNumericValue) {
        label += L" ";
        label += std::to_wstring(signal.primary);
        if (signal.hasSecondary) {
            label += L"/";
            label += std::to_wstring(signal.secondary);
        }
    }
    if (signal.kind == HudSignalKind::Consumable) {
        label += L" [";
        label += ConsumableEffectLabel(signal.consumableProfile);
        label += L"]";
    }
    label += signal.stableFrames >= 2 ? L" [repeat]" : L" [new]";
    return label;
}


static std::vector<HudSignal> g_hudSignals;
static std::vector<ConsumableState> g_consumableStates;
static LoadoutSnapshot g_loadoutSnapshot;
static KeybindSnapshot g_keybindSnapshot;

struct PreviewRect {
    int left;
    int top;
    int right;
    int bottom;
};

// Extract signed mouse coordinates without GET_X_LPARAM / GET_Y_LPARAM.
static int MouseX(LPARAM value) noexcept {
    return static_cast<int>(
        static_cast<short>(
            LOWORD(static_cast<ULONG_PTR>(value))
        )
    );
}

static int MouseY(LPARAM value) noexcept {
    return static_cast<int>(
        static_cast<short>(
            HIWORD(static_cast<ULONG_PTR>(value))
        )
    );
}

// Game input primitives for the combat controller.
// Inputs are only sent while the captured Roblox window is foreground.
static bool IsRobloxForeground() {
    return g_target && IsWindow(g_target) && GetForegroundWindow() == g_target;
}

static bool SendMouseClick(WORD buttonDown, WORD buttonUp) {
    if (!IsRobloxForeground()) return false;
    INPUT inputs[2]{};
    inputs[0].type = INPUT_MOUSE;
    inputs[0].mi.dwFlags = buttonDown;
    inputs[1].type = INPUT_MOUSE;
    inputs[1].mi.dwFlags = buttonUp;
    return SendInput(2, inputs, sizeof(INPUT)) == 2;
}

static bool SendGameKeyTap(WORD virtualKey) {
    if (!IsRobloxForeground() || virtualKey == 0) return false;
    INPUT inputs[2]{};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wVk = virtualKey;
    inputs[1].type = INPUT_KEYBOARD;
    inputs[1].ki.wVk = virtualKey;
    inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
    return SendInput(2, inputs, sizeof(INPUT)) == 2;
}

static ULONGLONG g_lastWeaponAttack = 0;
static constexpr ULONGLONG WEAPON_ATTACK_INTERVAL_MS = 280;

// Basic weapon attack: left-click at a bounded rate, never a held mouse button.
static bool TryWeaponAttack() {
    const ULONGLONG now = GetTickCount64();
    if (now - g_lastWeaponAttack < WEAPON_ATTACK_INTERVAL_MS) return false;
    if (!SendMouseClick(MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP)) return false;
    g_lastWeaponAttack = now;
    return true;
}

// Skill and food actions use the game's configured hotbar/keybinds.
// The caller must supply the actual key read from the game's Keybinds menu;
// no guessed skill/food keys are hard-coded here.
static bool TryUseSkillKey(WORD configuredKey) {
    return SendGameKeyTap(configuredKey);
}

static bool TryUseFoodKey(WORD configuredKey) {
    return SendGameKeyTap(configuredKey);
}

static WORD KeyNameToVirtualKey(const std::wstring& key) {
    if (key.size() == 1) {
        const wchar_t ch = key[0];
        if ((ch >= L'A' && ch <= L'Z') ||
            (ch >= L'0' && ch <= L'9')) {
            return static_cast<WORD>(ch);
        }
        return 0;
    }

    if (key.size() >= 2 && key[0] == L'F') {
        int value = 0;
        for (size_t i = 1; i < key.size(); ++i) {
            if (key[i] < L'0' || key[i] > L'9') return 0;
            value = value * 10 + static_cast<int>(key[i] - L'0');
        }
        if (value >= 1 && value <= 12) {
            return static_cast<WORD>(VK_F1 + value - 1);
        }
        return 0;
    }

    if (key == L"SPACE" || key == L"SPACEBAR") return VK_SPACE;
    if (key == L"SHIFT") return VK_SHIFT;
    if (key == L"LEFT SHIFT") return VK_LSHIFT;
    if (key == L"RIGHT SHIFT") return VK_RSHIFT;
    if (key == L"CTRL" || key == L"CONTROL") return VK_CONTROL;
    if (key == L"LEFT CTRL" || key == L"LEFT CONTROL") return VK_LCONTROL;
    if (key == L"RIGHT CTRL" || key == L"RIGHT CONTROL") return VK_RCONTROL;
    if (key == L"ALT") return VK_MENU;
    if (key == L"LEFT ALT") return VK_LMENU;
    if (key == L"RIGHT ALT") return VK_RMENU;
    if (key == L"TAB") return VK_TAB;
    if (key == L"ENTER" || key == L"RETURN") return VK_RETURN;
    if (key == L"ESC" || key == L"ESCAPE") return VK_ESCAPE;
    if (key == L"BACKSPACE") return VK_BACK;
    if (key == L"DELETE") return VK_DELETE;
    if (key == L"INSERT") return VK_INSERT;
    if (key == L"HOME") return VK_HOME;
    if (key == L"END") return VK_END;
    if (key == L"PAGEUP") return VK_PRIOR;
    if (key == L"PAGEDOWN") return VK_NEXT;
    if (key == L"UP") return VK_UP;
    if (key == L"DOWN") return VK_DOWN;
    if (key == L"LEFT") return VK_LEFT;
    if (key == L"RIGHT") return VK_RIGHT;
    return 0;
}

static WORD GetStableDetectedKey(
    KeybindActionKind kind,
    size_t ordinal
) {
    std::vector<KeybindBinding> bindings;
    const ULONGLONG now = GetTickCount64();

    {
        std::lock_guard<std::mutex> lock(g_ocrResultsMutex);
        if (g_keybindSnapshot.lastSeen == 0 ||
            now - g_keybindSnapshot.lastSeen > KEYBIND_CACHE_TTL_MS) {
            return 0;
        }
        bindings = g_keybindSnapshot.bindings;
    }

    size_t found = 0;
    for (const auto& binding : bindings) {
        if (binding.kind != kind || binding.stableFrames < 2 ||
            binding.explicitUnbound || binding.key.empty() ||
            now - binding.lastSeen > KEYBIND_CACHE_TTL_MS) {
            continue;
        }
        if (found++ == ordinal) {
            return KeyNameToVirtualKey(binding.key);
        }
    }
    return 0;
}

// These helpers deliberately require a repeated OCR match before sending a
// configured key. They are primitives for the later combat scheduler, not an
// always-on spam loop.
static bool TryUseDetectedSkill(size_t ordinal = 0) {
    return TryUseSkillKey(GetStableDetectedKey(KeybindActionKind::Skill, ordinal));
}

static bool TryUseDetectedSpecial(size_t ordinal = 0) {
    return TryUseSkillKey(GetStableDetectedKey(KeybindActionKind::Special, ordinal));
}

static bool TryUseDetectedFood(size_t ordinal = 0) {
    return TryUseFoodKey(GetStableDetectedKey(KeybindActionKind::Food, ordinal));
}

static bool TryUseDetectedItem(size_t ordinal = 0) {
    return TryUseFoodKey(GetStableDetectedKey(KeybindActionKind::Item, ordinal));
}


static void OcrWorker() {
    bool apartmentInitialized = false;

    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        apartmentInitialized = true;

        auto engine = WOCR::OcrEngine::TryCreateFromLanguage(
            WGL::Language(L"en-US")
        );
        if (!engine) {
            engine = WOCR::OcrEngine::TryCreateFromUserProfileLanguages();
        }
        if (!engine) {
            g_ocrFailed.store(true);
            if (apartmentInitialized) {
                winrt::uninit_apartment();
            }
            return;
        }

        g_ocrReady.store(true);

        while (!g_ocrStop.load()) {
            std::vector<uint8_t> pixels;
            int width = 0;
            int height = 0;

            {
                std::unique_lock<std::mutex> lock(g_ocrQueueMutex);
                g_ocrCv.wait(lock, [] {
                    return g_ocrStop.load() || !g_ocrQueuedPixels.empty();
                });

                if (g_ocrStop.load()) {
                    break;
                }

                pixels.swap(g_ocrQueuedPixels);
                width = g_ocrQueuedWidth;
                height = g_ocrQueuedHeight;
            }

            if (width < 32 || height < 32 ||
                pixels.size() != static_cast<size_t>(width) *
                    static_cast<size_t>(height) * 4) {
                continue;
            }

            try {
                const ULONGLONG started = GetTickCount64();

                WSS::DataWriter writer;
                writer.WriteBytes(
                    winrt::array_view<uint8_t const>(
                        pixels.data(),
                        pixels.data() + pixels.size()
                    )
                );

                auto buffer = writer.DetachBuffer();
                auto bitmap = WGI::SoftwareBitmap::CreateCopyFromBuffer(
                    buffer,
                    WGI::BitmapPixelFormat::Bgra8,
                    static_cast<INT32>(width),
                    static_cast<INT32>(height),
                    WGI::BitmapAlphaMode::Ignore
                );

                auto result = engine.RecognizeAsync(bitmap).get();

                std::vector<OcrOverlayLine> lines;
                lines.reserve(result.Lines().Size());

                for (const auto& line : result.Lines()) {
                    const auto text = line.Text();

                    if (text.empty()) {
                        continue;
                    }

                    bool hasBounds = false;
                    float minX = 0.0f;
                    float minY = 0.0f;
                    float maxX = 0.0f;
                    float maxY = 0.0f;

                    // OcrLine exposes words; each OcrWord supplies its own
                    // BoundingRect. Unite them to create a line-level box.
                    for (const auto& word : line.Words()) {
                        const auto wordBounds = word.BoundingRect();
                        if (wordBounds.Width <= 0.0f ||
                            wordBounds.Height <= 0.0f) {
                            continue;
                        }

                        if (!hasBounds) {
                            minX = wordBounds.X;
                            minY = wordBounds.Y;
                            maxX = wordBounds.X + wordBounds.Width;
                            maxY = wordBounds.Y + wordBounds.Height;
                            hasBounds = true;
                        }
                        else {
                            minX = std::min(minX, wordBounds.X);
                            minY = std::min(minY, wordBounds.Y);
                            maxX = std::max(maxX, wordBounds.X + wordBounds.Width);
                            maxY = std::max(maxY, wordBounds.Y + wordBounds.Height);
                        }
                    }

                    if (!hasBounds) {
                        continue;
                    }

                    OcrOverlayLine item{};
                    item.left = std::clamp(
                        static_cast<int>(std::floor(minX)), 0, width - 1);
                    item.top = std::clamp(
                        static_cast<int>(std::floor(minY)), 0, height - 1);
                    item.right = std::clamp(
                        static_cast<int>(std::ceil(maxX)), 0, width);
                    item.bottom = std::clamp(
                        static_cast<int>(std::ceil(maxY)), 0, height);
                    item.text.assign(text.c_str());

                    if (item.text.size() > 160) {
                        item.text.resize(160);
                    }

                    if (item.right > item.left && item.bottom > item.top) {
                        size_t redSamples = 0;
                        size_t totalSamples = 0;

                        // Sample the OCR word-box pixels from this exact frame.
                        // Red item labels are a candidate cooldown signal in
                        // this game's HUD; the text label is retained for review.
                        for (int sy = item.top; sy < item.bottom; sy += 2) {
                            for (int sx = item.left; sx < item.right; sx += 2) {
                                const size_t pixelOffset =
                                    (static_cast<size_t>(sy) * static_cast<size_t>(width) +
                                     static_cast<size_t>(sx)) * 4;
                                if (pixelOffset + 2 >= pixels.size()) continue;

                                const int blue = pixels[pixelOffset + 0];
                                const int green = pixels[pixelOffset + 1];
                                const int red = pixels[pixelOffset + 2];

                                ++totalSamples;
                                if (red >= 135 && red > green + 45 && red > blue + 45) {
                                    ++redSamples;
                                }
                            }
                        }

                        if (totalSamples > 0) {
                            item.redPixelRatio = static_cast<float>(redSamples) /
                                static_cast<float>(totalSamples);
                            item.redTextCandidate =
                                totalSamples >= 6 && item.redPixelRatio >= 0.16f;
                        }

                        lines.push_back(std::move(item));
                    }

                    if (lines.size() >= 64) {
                        break;
                    }
                }

                const DWORD elapsed = static_cast<DWORD>(
                    GetTickCount64() - started);

                {
                    std::lock_guard<std::mutex> lock(g_ocrResultsMutex);
                    g_hudSignals = ParseHudSignals(lines, g_hudSignals);
                    g_consumableStates = UpdateConsumableStates(
                        lines,
                        g_consumableStates
                    );
                    bool loadoutMenuVisible = false;
                    auto scannedLoadoutRows = ParseLoadoutRows(
                        lines,
                        g_loadoutSnapshot,
                        loadoutMenuVisible
                    );
                    g_loadoutSnapshot.visible = loadoutMenuVisible;
                    if (loadoutMenuVisible) {
                        if (!scannedLoadoutRows.empty()) {
                            g_loadoutSnapshot.rows = std::move(scannedLoadoutRows);
                        }
                        g_loadoutSnapshot.lastSeen = GetTickCount64();
                    }
                    else if (g_loadoutSnapshot.lastSeen == 0 ||
                        GetTickCount64() - g_loadoutSnapshot.lastSeen > LOADOUT_CACHE_TTL_MS) {
                        g_loadoutSnapshot.rows.clear();
                    }

                    g_keybindSnapshot = ParseKeybindSnapshot(lines, g_keybindSnapshot);
                    g_ocrLines = std::move(lines);
                    g_ocrLastResult = GetTickCount64();
                    g_ocrLastMs = elapsed;
                    g_ocrImageWidth = width;
                    g_ocrImageHeight = height;
                }

                g_ocrFailed.store(false);
            }
            catch (...) {
                // Keep the worker alive: a single unreadable frame should not
                // permanently disable OCR or affect the capture thread.
                g_ocrFailed.store(true);
            }
        }
    }
    catch (...) {
        g_ocrFailed.store(true);
    }

    g_ocrReady.store(false);

    if (apartmentInitialized) {
        try {
            winrt::uninit_apartment();
        }
        catch (...) {
        }
    }
}

static void StartOcrWorker() {
    g_ocrStop.store(false);
    g_ocrFailed.store(false);

    if (!g_ocrThread.joinable()) {
        g_ocrThread = std::thread(OcrWorker);
    }
}

static void StopOcrWorker() {
    g_ocrStop.store(true);
    g_ocrCv.notify_all();

    if (g_ocrThread.joinable()) {
        g_ocrThread.join();
    }

    g_ocrReady.store(false);
}

static void SubmitOcrFrame() {
    if (!g_ocrReady.load() || !g_frameReady ||
        !g_previewBits || g_width < 32 || g_height < 32) {
        return;
    }

    const ULONGLONG now = GetTickCount64();
    if (now - g_lastOcrSubmit < OCR_SUBMIT_INTERVAL_MS) {
        return;
    }

    const size_t bytes =
        static_cast<size_t>(g_width) *
        static_cast<size_t>(g_height) * 4;

    if (bytes == 0 || bytes > OCR_MAX_FRAME_BYTES) {
        return;
    }

    std::vector<uint8_t> snapshot(bytes);
    std::memcpy(snapshot.data(), g_previewBits, bytes);

    {
        std::lock_guard<std::mutex> lock(g_ocrQueueMutex);
        // Keep only the newest frame; OCR must never build an unbounded queue.
        g_ocrQueuedPixels = std::move(snapshot);
        g_ocrQueuedWidth = g_width;
        g_ocrQueuedHeight = g_height;
    }

    g_lastOcrSubmit = now;
    g_ocrCv.notify_one();
}

static void SetStatus(const wchar_t* text) {
    if (g_status) {
        SetWindowTextW(g_status, text);
    }
}

static void SetTrackingStatus() {
    if (!g_trackValid) {
        SetStatus(
            L"Tracking lost. Move the camera or select the player again."
        );
        return;
    }

    wchar_t text[256]{};

    swprintf_s(
        text,
        L"Tracking player | Center: X=%d Y=%d | Template: %dx%d",
        g_trackX + g_templateW / 2,
        g_trackY + g_templateH / 2,
        g_templateW,
        g_templateH
    );

    SetStatus(text);
}

static void ReleasePreview() {
    if (g_previewBitmap) {
        DeleteObject(g_previewBitmap);
    }

    g_previewBitmap = nullptr;
    g_previewBits = nullptr;

    g_width = 0;
    g_height = 0;
}

static void ClearTracking() {
    g_selecting = false;
    g_tracking = false;
    g_trackValid = false;

    g_template.clear();

    g_templateW = 0;
    g_templateH = 0;

    g_trackX = 0;
    g_trackY = 0;
}

static void StopCapture() {
    try {
        if (g_session) {
            g_session.Close();
        }
    }
    catch (...) {
    }

    try {
        if (g_framePool) {
            g_framePool.Close();
        }
    }
    catch (...) {
    }

    g_session = nullptr;
    g_framePool = nullptr;
    g_item = nullptr;

    if (g_staging) {
        g_staging->Release();
        g_staging = nullptr;
    }

    g_captureStarted = false;
    g_frameReady = false;

    ClearTracking();
    ReleasePreview();
}

BOOL CALLBACK FindRobloxCallback(HWND hwnd, LPARAM data) {
    if (!IsWindowVisible(hwnd) || GetWindow(hwnd, GW_OWNER) != nullptr) {
        return TRUE;
    }

    wchar_t title[512]{};
    GetWindowTextW(hwnd, title, 512);

    if (std::wstring(title).find(L"Roblox") != std::wstring::npos) {
        *reinterpret_cast<HWND*>(data) = hwnd;
        return FALSE;
    }

    return TRUE;
}

static HWND FindRobloxWindow() {
    HWND found = nullptr;

    EnumWindows(
        FindRobloxCallback,
        reinterpret_cast<LPARAM>(&found)
    );

    return found;
}

static bool CreateCaptureDevice() {
    if (g_d3dDevice) {
        return true;
    }

    D3D_FEATURE_LEVEL level{};

    const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0
    };

    HRESULT hr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        levels,
        ARRAYSIZE(levels),
        D3D11_SDK_VERSION,
        &g_d3dDevice,
        &level,
        &g_d3dContext
    );

    if (FAILED(hr)) {
        hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_WARP,
            nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels + 1,
            ARRAYSIZE(levels) - 1,
            D3D11_SDK_VERSION,
            &g_d3dDevice,
            &level,
            &g_d3dContext
        );
    }

    return SUCCEEDED(hr);
}

static bool StartCapture(HWND hwnd) {
    StopCapture();

    if (!IsWindow(hwnd) || IsIconic(hwnd)) {
        SetStatus(
            L"Roblox not found or minimized. Keep the game visible."
        );
        return false;
    }

    try {
        if (!CreateCaptureDevice()) {
            SetStatus(L"Could not create Direct3D device.");
            return false;
        }

        auto dxgiDevice = winrt::com_ptr<IDXGIDevice>{};

        winrt::check_hresult(
            g_d3dDevice->QueryInterface(
                __uuidof(IDXGIDevice),
                dxgiDevice.put_void()
            )
        );

        winrt::com_ptr<IInspectable> inspectable;

        winrt::check_hresult(
            CreateDirect3D11DeviceFromDXGIDevice(
                dxgiDevice.get(),
                inspectable.put()
            )
        );

        auto winrtDevice =
            inspectable.as<WDXD::IDirect3DDevice>();

        auto factory =
            winrt::get_activation_factory<
                WGC::GraphicsCaptureItem,
                IGraphicsCaptureItemInterop
            >();

        winrt::check_hresult(
            factory->CreateForWindow(
                hwnd,
                winrt::guid_of<WGC::GraphicsCaptureItem>(),
                winrt::put_abi(g_item)
            )
        );

        auto size = g_item.Size();

        if (size.Width <= 0 || size.Height <= 0) {
            SetStatus(
                L"Windows returned an invalid capture size."
            );

            StopCapture();
            return false;
        }

        g_framePool =
            WGC::Direct3D11CaptureFramePool::CreateFreeThreaded(
                winrtDevice,
                WDX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                2,
                size
            );

        g_session = g_framePool.CreateCaptureSession(g_item);
        g_session.StartCapture();

        g_target = hwnd;
        g_captureStarted = true;

        SetStatus(
            L"Capture active. Drag a rectangle around your Roblox character."
        );

        return true;
    }
    catch (winrt::hresult_error const& e) {
        std::wstring message = L"Windows Graphics Capture error: ";
        message += e.message().c_str();

        SetStatus(message.c_str());

        StopCapture();
        return false;
    }
    catch (...) {
        SetStatus(
            L"Unexpected error while starting capture."
        );

        StopCapture();
        return false;
    }
}

static bool EnsureStagingTexture(
    D3D11_TEXTURE2D_DESC const& desc
) {
    if (g_staging) {
        D3D11_TEXTURE2D_DESC old{};
        g_staging->GetDesc(&old);

        if (
            old.Width == desc.Width &&
            old.Height == desc.Height &&
            old.Format == desc.Format
        ) {
            return true;
        }

        g_staging->Release();
        g_staging = nullptr;
    }

    D3D11_TEXTURE2D_DESC stagingDesc = desc;

    stagingDesc.BindFlags = 0;
    stagingDesc.MiscFlags = 0;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    return SUCCEEDED(
        g_d3dDevice->CreateTexture2D(
            &stagingDesc,
            nullptr,
            &g_staging
        )
    );
}

static bool EnsurePreviewBitmap(int w, int h) {
    if (
        g_previewBitmap &&
        w == g_width &&
        h == g_height
    ) {
        return true;
    }

    ReleasePreview();

    BITMAPINFO bmi{};

    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    HDC screen = GetDC(nullptr);

    g_previewBitmap = CreateDIBSection(
        screen,
        &bmi,
        DIB_RGB_COLORS,
        &g_previewBits,
        nullptr,
        0
    );

    ReleaseDC(nullptr, screen);

    if (!g_previewBitmap || !g_previewBits) {
        ReleasePreview();
        return false;
    }

    g_width = w;
    g_height = h;

    return true;
}

static uint8_t GrayAt(int x, int y) {
    if (
        !g_previewBits ||
        x < 0 ||
        y < 0 ||
        x >= g_width ||
        y >= g_height
    ) {
        return 0;
    }

    const auto* pixels =
        static_cast<const uint8_t*>(g_previewBits);

    const size_t index =
        (static_cast<size_t>(y) * g_width + x) * 4;

    const int b = pixels[index + 0];
    const int g = pixels[index + 1];
    const int r = pixels[index + 2];

    return static_cast<uint8_t>(
        (r * 77 + g * 150 + b * 29) >> 8
    );
}

struct EdgeStats {
    double mean = 0.0;
    double density = 0.0;
};

static EdgeStats MeasureEdges(int left, int top, int width, int height, int step) {
    EdgeStats stats{};
    if (width < 8 || height < 8) {
        return stats;
    }

    uint64_t magnitudeSum = 0;
    uint64_t edgeCount = 0;
    uint64_t sampleCount = 0;

    const int right = std::min(g_width - 4, left + width);
    const int bottom = std::min(g_height - 4, top + height);

    for (int y = std::max(4, top + 3); y < bottom - 3; y += step) {
        for (int x = std::max(4, left + 3); x < right - 3; x += step) {
            const int gx = std::abs(
                static_cast<int>(GrayAt(x + 3, y)) -
                static_cast<int>(GrayAt(x - 3, y))
            );
            const int gy = std::abs(
                static_cast<int>(GrayAt(x, y + 3)) -
                static_cast<int>(GrayAt(x, y - 3))
            );

            const int magnitude = (gx + gy) / 2;
            magnitudeSum += static_cast<uint64_t>(magnitude);

            if (magnitude >= 22) {
                ++edgeCount;
            }

            ++sampleCount;
        }
    }

    if (sampleCount != 0) {
        stats.mean = static_cast<double>(magnitudeSum) /
            static_cast<double>(sampleCount);
        stats.density = static_cast<double>(edgeCount) /
            static_cast<double>(sampleCount);
    }

    return stats;
}

static double Clamp01(double value) noexcept {
    return std::clamp(value, 0.0, 1.0);
}

static void ScanPlayerCandidate() {
    if (!g_frameReady || !g_previewBits || g_width < 160 || g_height < 160) {
        g_playerCandidate.valid = false;
        g_playerCandidateStableFrames = 0;
        return;
    }

    const ULONGLONG started = GetTickCount64();

    PlayerCandidate best{};
    double bestScore = 0.0;

    // Roblox third-person view normally places the local avatar near the
    // horizontal center and below the vertical midpoint. Search a bounded
    // region rather than scanning the whole frame.
    const double heightFractions[] = { 0.13, 0.17, 0.21, 0.25 };
    const int scanLeft = static_cast<int>(g_width * 0.34);
    const int scanRight = static_cast<int>(g_width * 0.66);
    const int scanTop = static_cast<int>(g_height * 0.34);
    const int scanBottom = static_cast<int>(g_height * 0.78);

    for (double fraction : heightFractions) {
        const int h = std::clamp(
            static_cast<int>(g_height * fraction),
            64,
            std::max(64, static_cast<int>(g_height * 0.30))
        );
        const int w = std::clamp(static_cast<int>(h * 0.42), 28, 120);

        const int stepX = std::max(10, w / 4);
        const int stepY = std::max(10, h / 5);

        for (int centerY = scanTop; centerY <= scanBottom; centerY += stepY) {
            const int top = centerY - h / 2;
            if (top < 4 || top + h >= g_height - 4) {
                continue;
            }

            for (int centerX = scanLeft; centerX <= scanRight; centerX += stepX) {
                const int left = centerX - w / 2;
                if (left < 4 || left + w >= g_width - 4) {
                    continue;
                }

                const EdgeStats inside = MeasureEdges(left, top, w, h, 6);

                // Measure a thin outside ring to reject windows that simply
                // cover a uniformly detailed part of the background.
                const int margin = 8;
                const EdgeStats topRing = MeasureEdges(
                    left - margin, top - margin, w + margin * 2, margin + 4, 6
                );
                const EdgeStats bottomRing = MeasureEdges(
                    left - margin, top + h - 4, w + margin * 2, margin + 4, 6
                );
                const EdgeStats leftRing = MeasureEdges(
                    left - margin, top, margin + 4, h, 6
                );
                const EdgeStats rightRing = MeasureEdges(
                    left + w - 4, top, margin + 4, h, 6
                );

                const double ringMean = (
                    topRing.mean + bottomRing.mean +
                    leftRing.mean + rightRing.mean
                ) * 0.25;

                const double edgeScore = Clamp01(inside.mean / 38.0);
                const double contrastScore = Clamp01(
                    (inside.mean - ringMean + 5.0) / 24.0
                );
                const double densityScore = Clamp01(inside.density / 0.42);

                const double normalizedX =
                    (static_cast<double>(centerX) / g_width - 0.5) / 0.20;
                const double normalizedY =
                    (static_cast<double>(centerY) / g_height - 0.61) / 0.24;

                const double centerScore = std::exp(
                    -0.5 * (
                        normalizedX * normalizedX +
                        normalizedY * normalizedY
                    )
                );

                const double score =
                    0.38 * edgeScore +
                    0.20 * contrastScore +
                    0.17 * densityScore +
                    0.25 * centerScore;

                if (score > bestScore) {
                    bestScore = score;
                    best.left = left;
                    best.top = top;
                    best.right = left + w;
                    best.bottom = top + h;
                    best.score = score;
                    best.valid = true;
                }
            }
        }
    }

    // Require temporal consistency before drawing a candidate. This prevents
    // one-frame noise from looking like a confirmed player detection.
    if (best.valid && best.score >= 0.50) {
        if (g_playerCandidate.valid) {
            const int oldX = (g_playerCandidate.left + g_playerCandidate.right) / 2;
            const int oldY = (g_playerCandidate.top + g_playerCandidate.bottom) / 2;
            const int newX = (best.left + best.right) / 2;
            const int newY = (best.top + best.bottom) / 2;

            const int dx = newX - oldX;
            const int dy = newY - oldY;
            const double distance = std::sqrt(
                static_cast<double>(dx * dx + dy * dy)
            );

            const int tolerance = std::max(
                24,
                (g_playerCandidate.bottom - g_playerCandidate.top) / 3
            );

            if (distance <= tolerance) {
                g_playerCandidate.left =
                    (g_playerCandidate.left * 2 + best.left) / 3;
                g_playerCandidate.top =
                    (g_playerCandidate.top * 2 + best.top) / 3;
                g_playerCandidate.right =
                    (g_playerCandidate.right * 2 + best.right) / 3;
                g_playerCandidate.bottom =
                    (g_playerCandidate.bottom * 2 + best.bottom) / 3;
                g_playerCandidate.score =
                    g_playerCandidate.score * 0.55 + best.score * 0.45;
                ++g_playerCandidateStableFrames;
            }
            else {
                g_playerCandidate = best;
                g_playerCandidateStableFrames = 1;
            }
        }
        else {
            g_playerCandidate = best;
            g_playerCandidateStableFrames = 1;
        }
    }
    else {
        g_playerCandidate.valid = false;
        g_playerCandidateStableFrames = 0;
    }

    g_playerScanMs = static_cast<DWORD>(GetTickCount64() - started);
    g_lastPlayerScan = GetTickCount64();

    if (!g_tracking) {
        int yellow = 0;
        int blue = 0;
        int green = 0;

        for (const auto& box : g_landmarks) {
            if (box.kind == 1) ++yellow;
            else if (box.kind == 2) ++blue;
            else if (box.kind == 3) ++green;
        }

        wchar_t status[256]{};

        if (g_playerCandidate.valid && g_playerCandidateStableFrames >= 2) {
            swprintf_s(
                status,
                L"Player candidate? %.2f | stable %d | Y:%d B:%d G:%d | %lu ms",
                g_playerCandidate.score,
                g_playerCandidateStableFrames,
                yellow, blue, green,
                static_cast<unsigned long>(g_playerScanMs)
            );
        }
        else {
            swprintf_s(
                status,
                L"Searching player region | Y:%d B:%d G:%d | %lu ms | F1/F2 overlays",
                yellow, blue, green,
                static_cast<unsigned long>(g_playerScanMs)
            );
        }

        SetStatus(status);
    }
}


static std::filesystem::path GetExecutableDirectory() {
    wchar_t modulePath[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, modulePath, MAX_PATH);

    if (length == 0 || length >= MAX_PATH) {
        return std::filesystem::current_path();
    }

    return std::filesystem::path(modulePath).parent_path();
}

static bool InitializeCharacterDetector() {
    try {
        const std::filesystem::path modelPath =
            GetExecutableDirectory() / L"rblx-yolo-cheetah.onnx";

        if (!std::filesystem::exists(modelPath)) {
            SetStatus(L"Character model is missing beside USoulVision.exe.");
            return false;
        }

        SetStatus(L"Loading Roblox character model...");

        g_ortEnv = std::make_unique<Ort::Env>(
            ORT_LOGGING_LEVEL_WARNING,
            "USoulVision"
        );

        Ort::SessionOptions options;
        options.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
        options.SetIntraOpNumThreads(2);
        options.SetInterOpNumThreads(1);
        options.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);

        g_ortSession = std::make_unique<Ort::Session>(
            *g_ortEnv,
            modelPath.c_str(),
            options
        );

        if (g_ortSession->GetInputCount() != 1 ||
            g_ortSession->GetOutputCount() < 1) {
            g_ortSession.reset();
            g_ortEnv.reset();
            SetStatus(L"Character model has an unexpected input/output layout.");
            return false;
        }

        const auto inputInfo =
            g_ortSession->GetInputTypeInfo(0).GetTensorTypeAndShapeInfo();
        const auto inputShape = inputInfo.GetShape();

        if (inputShape.size() != 4 ||
            inputShape[1] != 3 ||
            inputShape[2] != MODEL_INPUT_HEIGHT ||
            inputShape[3] != MODEL_INPUT_WIDTH) {
            g_ortSession.reset();
            g_ortEnv.reset();
            SetStatus(L"Character model input shape is not the expected 1024x576.");
            return false;
        }

        g_detectorFailed = false;
        g_detectorReady = true;
        return true;
    }
    catch (const Ort::Exception&) {
        g_ortSession.reset();
        g_ortEnv.reset();
        g_detectorReady = false;
        SetStatus(L"Could not load the ONNX character model/runtime.");
        return false;
    }
    catch (...) {
        g_ortSession.reset();
        g_ortEnv.reset();
        g_detectorReady = false;
        SetStatus(L"Could not initialize automatic character detection.");
        return false;
    }
}

static void BuildCharacterModelInput(
    const std::vector<uint8_t>& frame,
    int sourceWidth,
    int sourceHeight,
    std::vector<float>& tensor,
    float& scale,
    int& padX,
    int& padY
) {
    constexpr int inputWidth = MODEL_INPUT_WIDTH;
    constexpr int inputHeight = MODEL_INPUT_HEIGHT;
    constexpr size_t planeSize =
        static_cast<size_t>(inputWidth) * inputHeight;

    const float padValue = 114.0f / 255.0f;
    std::fill(tensor.begin(), tensor.end(), padValue);

    scale = std::min(
        static_cast<float>(inputWidth) / static_cast<float>(sourceWidth),
        static_cast<float>(inputHeight) / static_cast<float>(sourceHeight)
    );

    const int resizedWidth = std::clamp(
        static_cast<int>(std::round(sourceWidth * scale)),
        1,
        inputWidth
    );

    const int resizedHeight = std::clamp(
        static_cast<int>(std::round(sourceHeight * scale)),
        1,
        inputHeight
    );

    padX = (inputWidth - resizedWidth) / 2;
    padY = (inputHeight - resizedHeight) / 2;

    for (int y = 0; y < resizedHeight; ++y) {
        const float sourceY =
            std::clamp((static_cast<float>(y) + 0.5f) / scale - 0.5f,
                       0.0f, static_cast<float>(sourceHeight - 1));

        const int y0 = static_cast<int>(sourceY);
        const int y1 = std::min(y0 + 1, sourceHeight - 1);
        const float fy = sourceY - static_cast<float>(y0);

        for (int x = 0; x < resizedWidth; ++x) {
            const float sourceX =
                std::clamp((static_cast<float>(x) + 0.5f) / scale - 0.5f,
                           0.0f, static_cast<float>(sourceWidth - 1));

            const int x0 = static_cast<int>(sourceX);
            const int x1 = std::min(x0 + 1, sourceWidth - 1);
            const float fx = sourceX - static_cast<float>(x0);

            const size_t i00 =
                (static_cast<size_t>(y0) * sourceWidth + x0) * 4;
            const size_t i10 =
                (static_cast<size_t>(y0) * sourceWidth + x1) * 4;
            const size_t i01 =
                (static_cast<size_t>(y1) * sourceWidth + x0) * 4;
            const size_t i11 =
                (static_cast<size_t>(y1) * sourceWidth + x1) * 4;

            const size_t destination =
                static_cast<size_t>(y + padY) * inputWidth + (x + padX);

            // The capture bitmap is BGRA; YOLO expects RGB in NCHW order.
            for (int channel = 0; channel < 3; ++channel) {
                const int sourceChannel = 2 - channel;

                const float p00 = static_cast<float>(frame[i00 + sourceChannel]);
                const float p10 = static_cast<float>(frame[i10 + sourceChannel]);
                const float p01 = static_cast<float>(frame[i01 + sourceChannel]);
                const float p11 = static_cast<float>(frame[i11 + sourceChannel]);

                const float top = p00 + (p10 - p00) * fx;
                const float bottom = p01 + (p11 - p01) * fx;
                const float pixel = top + (bottom - top) * fy;

                tensor[static_cast<size_t>(channel) * planeSize + destination] =
                    pixel / 255.0f;
            }
        }
    }
}

static std::vector<CharacterDetection> RunCharacterDetector(
    const std::vector<uint8_t>& frame,
    int sourceWidth,
    int sourceHeight
) {
    std::vector<CharacterDetection> detections;

    if (!g_ortSession || sourceWidth <= 0 || sourceHeight <= 0) {
        return detections;
    }

    const size_t expectedBytes =
        static_cast<size_t>(sourceWidth) * sourceHeight * 4;

    if (frame.size() != expectedBytes) {
        return detections;
    }

    constexpr size_t tensorSize =
        static_cast<size_t>(3) * MODEL_INPUT_WIDTH * MODEL_INPUT_HEIGHT;

    std::vector<float> inputValues(tensorSize);

    float scale = 1.0f;
    int padX = 0;
    int padY = 0;

    BuildCharacterModelInput(
        frame,
        sourceWidth,
        sourceHeight,
        inputValues,
        scale,
        padX,
        padY
    );

    const std::array<int64_t, 4> inputShape{
        1,
        3,
        MODEL_INPUT_HEIGHT,
        MODEL_INPUT_WIDTH
    };

    Ort::MemoryInfo memoryInfo =
        Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);

    Ort::Value inputTensor = Ort::Value::CreateTensor<float>(
        memoryInfo,
        inputValues.data(),
        inputValues.size(),
        inputShape.data(),
        inputShape.size()
    );

    Ort::AllocatorWithDefaultOptions allocator;

    auto inputName = g_ortSession->GetInputNameAllocated(0, allocator);
    auto outputName = g_ortSession->GetOutputNameAllocated(0, allocator);

    const char* inputNames[] = { inputName.get() };
    const char* outputNames[] = { outputName.get() };

    auto outputTensors = g_ortSession->Run(
        Ort::RunOptions{ nullptr },
        inputNames,
        &inputTensor,
        1,
        outputNames,
        1
    );

    if (outputTensors.empty() || !outputTensors[0].IsTensor()) {
        return detections;
    }

    const auto outputInfo =
        outputTensors[0].GetTensorTypeAndShapeInfo();
    const auto outputShape = outputInfo.GetShape();

    // YOLO26 nms=False output: [1, max_det, 6] with xyxy, confidence, class.
    if (outputShape.size() != 3 ||
        outputShape[0] != 1 ||
        outputShape[2] < 6) {
        return detections;
    }

    const size_t rowCount = static_cast<size_t>(outputShape[1]);
    const size_t rowStride = static_cast<size_t>(outputShape[2]);
    const float* output = outputTensors[0].GetTensorData<float>();

    detections.reserve(std::min<size_t>(rowCount, 32));

    for (size_t i = 0; i < rowCount; ++i) {
        const float* row = output + i * rowStride;

        const float score = row[4];
        const float classId = row[5];

        if (!std::isfinite(score) ||
            score < MODEL_CONFIDENCE_THRESHOLD ||
            !std::isfinite(classId) ||
            static_cast<int>(std::round(classId)) != 0) {
            continue;
        }

        const float leftInput = (row[0] - static_cast<float>(padX)) / scale;
        const float topInput = (row[1] - static_cast<float>(padY)) / scale;
        const float rightInput = (row[2] - static_cast<float>(padX)) / scale;
        const float bottomInput = (row[3] - static_cast<float>(padY)) / scale;

        CharacterDetection box{};
        box.left = std::clamp(static_cast<int>(std::round(leftInput)), 0, sourceWidth - 1);
        box.top = std::clamp(static_cast<int>(std::round(topInput)), 0, sourceHeight - 1);
        box.right = std::clamp(static_cast<int>(std::round(rightInput)), 0, sourceWidth - 1);
        box.bottom = std::clamp(static_cast<int>(std::round(bottomInput)), 0, sourceHeight - 1);
        box.confidence = score;

        if (box.right - box.left < 4 || box.bottom - box.top < 6) {
            continue;
        }

        detections.push_back(box);
    }

    // In a third-person single-player view, the local avatar is usually the
    // lower, near-centre character. This is a ranking cue, not a guarantee.
    int bestIndex = -1;
    float bestLikelihood = -1.0f;

    for (size_t i = 0; i < detections.size(); ++i) {
        auto& box = detections[i];

        const float centerX =
            (static_cast<float>(box.left + box.right) * 0.5f) /
            static_cast<float>(sourceWidth);

        const float centerY =
            (static_cast<float>(box.top + box.bottom) * 0.5f) /
            static_cast<float>(sourceHeight);

        const float heightFraction =
            static_cast<float>(box.bottom - box.top) /
            static_cast<float>(sourceHeight);

        const float horizontalScore =
            1.0f - std::clamp(std::abs(centerX - 0.5f) / 0.42f, 0.0f, 1.0f);

        const float lowerScreenScore =
            std::clamp((centerY - 0.28f) / 0.58f, 0.0f, 1.0f);

        const float expectedSizeScore =
            std::exp(-std::abs(heightFraction - 0.16f) / 0.14f);

        box.playerLikelihood =
            0.45f * horizontalScore +
            0.35f * lowerScreenScore +
            0.20f * expectedSizeScore;

        if (box.playerLikelihood > bestLikelihood) {
            bestLikelihood = box.playerLikelihood;
            bestIndex = static_cast<int>(i);
        }
    }

    if (bestIndex >= 0 && detections[static_cast<size_t>(bestIndex)].playerLikelihood >= 0.30f) {
        detections[static_cast<size_t>(bestIndex)].likelyLocalPlayer = true;
    }

    return detections;
}

// Called while g_characterResultsMutex is held, once per new inference result.
static void UpdateTargetCandidateLocked(const std::vector<CharacterDetection>& detections, int frameWidth, int frameHeight) {
    const double frameDiagonal = std::hypot(
        static_cast<double>(frameWidth),
        static_cast<double>(frameHeight));
    if (frameDiagonal <= 1.0) {
        g_targetCandidateValid = false;
        g_targetCandidateStableFrames = 0;
        return;
    }

    const double centerX = frameWidth * 0.5;
    const double centerY = frameHeight * 0.5;
    double bestScore = -1.0;
    const CharacterDetection* best = nullptr;

    for (const auto& box : detections) {
        if (box.likelyLocalPlayer || box.right <= box.left || box.bottom <= box.top)
            continue;
        const double x = (box.left + box.right) * 0.5;
        const double y = (box.top + box.bottom) * 0.5;
        const double distance = std::hypot(x - centerX, y - centerY);
        const double centerScore = std::clamp(1.0 - distance / frameDiagonal, 0.0, 1.0);
        const double score = 0.75 * centerScore + 0.25 * box.confidence;
        if (score > bestScore) {
            bestScore = score;
            best = &box;
        }
    }

    if (!best) {
        g_targetCandidateValid = false;
        g_targetCandidateStableFrames = 0;
        g_targetCandidateScore = 0.0f;
        return;
    }

    const double newX = (best->left + best->right) * 0.5;
    const double newY = (best->top + best->bottom) * 0.5;
    const double oldX = (g_targetCandidate.left + g_targetCandidate.right) * 0.5;
    const double oldY = (g_targetCandidate.top + g_targetCandidate.bottom) * 0.5;
    const double associationLimit = frameDiagonal * 0.14;
    const bool sameTrack = g_targetCandidateValid &&
        std::hypot(newX - oldX, newY - oldY) <= associationLimit;

    g_targetCandidate = *best;
    g_targetCandidateValid = true;
    g_targetCandidateStableFrames = sameTrack
        ? std::min(g_targetCandidateStableFrames + 1, 999)
        : 1;
    g_targetCandidateScore = static_cast<float>(bestScore);
}

static void CharacterDetectorLoop() {
    uint64_t lastProcessedSequence = 0;

    while (!g_detectorStop.load()) {
        std::vector<uint8_t> frame;
        int width = 0;
        int height = 0;
        uint64_t sequence = 0;

        {
            std::unique_lock<std::mutex> lock(g_detectorQueueMutex);

            g_detectorCv.wait(lock, [&] {
                return g_detectorStop.load() ||
                    g_detectorQueuedSequence != lastProcessedSequence;
            });

            if (g_detectorStop.load()) {
                break;
            }

            if (g_detectorQueuedSequence == lastProcessedSequence) {
                continue;
            }

            frame = g_detectorQueuedFrame;
            width = g_detectorQueuedWidth;
            height = g_detectorQueuedHeight;
            sequence = g_detectorQueuedSequence;
        }

        if (sequence == lastProcessedSequence) {
            continue;
        }

        lastProcessedSequence = sequence;

        const ULONGLONG started = GetTickCount64();

        try {
            auto result = RunCharacterDetector(frame, width, height);
            const DWORD elapsed =
                static_cast<DWORD>(GetTickCount64() - started);

            {
                std::lock_guard<std::mutex> lock(g_characterResultsMutex);
                g_characterDetections = std::move(result);
                UpdateTargetCandidateLocked(g_characterDetections, width, height);
                g_detectorInferenceMs = elapsed;
                g_detectorFailed = false;
            }
        }
        catch (...) {
            std::lock_guard<std::mutex> lock(g_characterResultsMutex);
            g_detectorFailed = true;
            g_targetCandidateValid = false;
            g_targetCandidateStableFrames = 0;
            g_targetCandidateScore = 0.0f;
        }
    }
}

static void StartCharacterDetectorWorker() {
    if (!g_detectorReady.load() || g_detectorThread.joinable()) {
        return;
    }

    g_detectorStop = false;
    g_detectorThread = std::thread(CharacterDetectorLoop);
}

static void SubmitCharacterFrame() {
    if (!g_detectorReady.load() ||
        !g_previewBits ||
        g_width <= 0 ||
        g_height <= 0) {
        return;
    }

    const ULONGLONG now = GetTickCount64();

    if (now - g_lastDetectorSubmit < MODEL_SUBMIT_INTERVAL_MS) {
        return;
    }

    const size_t bytes =
        static_cast<size_t>(g_width) * g_height * 4;

    std::vector<uint8_t> copy(bytes);

    std::memcpy(
        copy.data(),
        g_previewBits,
        bytes
    );

    {
        std::lock_guard<std::mutex> lock(g_detectorQueueMutex);
        g_detectorQueuedFrame = std::move(copy);
        g_detectorQueuedWidth = g_width;
        g_detectorQueuedHeight = g_height;
        ++g_detectorQueuedSequence;
    }

    g_lastDetectorSubmit = now;
    g_detectorCv.notify_one();
}

static void UpdateCharacterDetectorStatus() {
    if (!g_detectorReady.load()) {
        return;
    }

    const ULONGLONG now = GetTickCount64();

    if (now - g_lastDetectorStatus < 500) {
        return;
    }

    g_lastDetectorStatus = now;

    int count = 0;
    DWORD elapsed = 0;
    bool failed = false;
    float localLikelihood = 0.0f;
    bool localFound = false;

    {
        std::lock_guard<std::mutex> lock(g_characterResultsMutex);

        count = static_cast<int>(g_characterDetections.size());
        elapsed = g_detectorInferenceMs;
        failed = g_detectorFailed;

        for (const auto& box : g_characterDetections) {
            if (box.likelyLocalPlayer) {
                localFound = true;
                localLikelihood = box.playerLikelihood;
                break;
            }
        }
    }

    wchar_t status[256]{};

    if (failed) {
        swprintf_s(status, L"Roblox character detector error. No movement is enabled.");
    }
    else if (localFound) {
        swprintf_s(
            status,
            L"Roblox vision | %d character(s) | likely player %.2f | inference %lu ms",
            count,
            localLikelihood,
            static_cast<unsigned long>(elapsed)
        );
    }
    else {
        swprintf_s(
            status,
            L"Roblox vision | %d character(s) | player not confirmed | inference %lu ms",
            count,
            static_cast<unsigned long>(elapsed)
        );
    }

    SetStatus(status);
}

static void StopCharacterDetector() {
    g_detectorStop = true;
    g_detectorCv.notify_all();

    if (g_detectorThread.joinable()) {
        g_detectorThread.join();
    }

    {
        std::lock_guard<std::mutex> lock(g_detectorQueueMutex);
        g_detectorQueuedFrame.clear();
        g_detectorQueuedWidth = 0;
        g_detectorQueuedHeight = 0;
        g_detectorQueuedSequence = 0;
    }

    {
        std::lock_guard<std::mutex> lock(g_characterResultsMutex);
        g_characterDetections.clear();
        g_targetCandidate = {};
        g_targetCandidateValid = false;
        g_targetCandidateStableFrames = 0;
        g_targetCandidateScore = 0.0f;
    }

    g_detectorReady = false;
    g_ortSession.reset();
    g_ortEnv.reset();
}

static bool CreateTemplate(
    int x1,
    int y1,
    int x2,
    int y2
) {
    int left = std::min(x1, x2);
    int top = std::min(y1, y2);
    int right = std::max(x1, x2);
    int bottom = std::max(y1, y2);

    left = std::clamp(left, 0, g_width);
    top = std::clamp(top, 0, g_height);
    right = std::clamp(right, 0, g_width);
    bottom = std::clamp(bottom, 0, g_height);

    const int w = right - left;
    const int h = bottom - top;

    if (w < 12 || h < 12) {
        SetStatus(
            L"Selection too small. Select the whole character."
        );
        return false;
    }

    if (
        w > MAX_TEMPLATE_WIDTH ||
        h > MAX_TEMPLATE_HEIGHT
    ) {
        SetStatus(
            L"Selection too large. Select a tighter area around the character."
        );
        return false;
    }

    g_template.resize(
        static_cast<size_t>(w) * h
    );

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            g_template[
                static_cast<size_t>(y) * w + x
            ] = GrayAt(left + x, top + y);
        }
    }

    g_templateW = w;
    g_templateH = h;

    g_trackX = left;
    g_trackY = top;

    g_tracking = true;
    g_trackValid = true;

    SetTrackingStatus();

    return true;
}

static void TrackPlayer() {
    if (
        !g_tracking ||
        !g_trackValid ||
        g_template.empty() ||
        !g_frameReady
    ) {
        return;
    }

    const int minX =
        std::max(0, g_trackX - SEARCH_RADIUS);

    const int minY =
        std::max(0, g_trackY - SEARCH_RADIUS);

    const int maxX =
        std::min(
            g_width - g_templateW,
            g_trackX + SEARCH_RADIUS
        );

    const int maxY =
        std::min(
            g_height - g_templateH,
            g_trackY + SEARCH_RADIUS
        );

    if (maxX < minX || maxY < minY) {
        g_trackValid = false;
        SetTrackingStatus();
        return;
    }

    double bestScore = 1e9;

    int bestX = g_trackX;
    int bestY = g_trackY;

    for (
        int y = minY;
        y <= maxY;
        y += SEARCH_STEP
    ) {
        for (
            int x = minX;
            x <= maxX;
            x += SEARCH_STEP
        ) {
            uint64_t difference = 0;
            uint64_t samples = 0;

            for (
                int ty = 0;
                ty < g_templateH;
                ty += TEMPLATE_SAMPLE_STEP
            ) {
                for (
                    int tx = 0;
                    tx < g_templateW;
                    tx += TEMPLATE_SAMPLE_STEP
                ) {
                    const uint8_t current =
                        GrayAt(x + tx, y + ty);

                    const uint8_t original =
                        g_template[
                            static_cast<size_t>(ty) *
                            g_templateW + tx
                        ];

                    difference += static_cast<uint64_t>(
                        std::abs(
                            static_cast<int>(current) -
                            static_cast<int>(original)
                        )
                    );

                    ++samples;
                }
            }

            if (samples == 0) {
                continue;
            }

            const double score =
                static_cast<double>(difference) /
                static_cast<double>(samples);

            if (score < bestScore) {
                bestScore = score;
                bestX = x;
                bestY = y;
            }
        }
    }

    if (bestScore <= MAX_TRACK_ERROR) {
        g_trackX = bestX;
        g_trackY = bestY;
        g_trackValid = true;
    }
    else {
        g_trackValid = false;
    }

    SetTrackingStatus();
}

static uint8_t ClassifyScenePixel(int x, int y) noexcept {
    if (!g_previewBits || x < 0 || y < 0 || x >= g_width || y >= g_height) {
        return 0;
    }

    const auto* pixels = static_cast<const uint8_t*>(g_previewBits);
    const size_t index = (static_cast<size_t>(y) * g_width + x) * 4;

    const double b = pixels[index + 0] / 255.0;
    const double g = pixels[index + 1] / 255.0;
    const double r = pixels[index + 2] / 255.0;

    const double maximum = std::max({ r, g, b });
    const double minimum = std::min({ r, g, b });
    const double delta = maximum - minimum;

    if (maximum < 0.30 || delta < 0.12) {
        return 0;
    }

    double hue = 0.0;
    if (delta > 0.0001) {
        if (maximum == r) {
            hue = 60.0 * std::fmod((g - b) / delta, 6.0);
        }
        else if (maximum == g) {
            hue = 60.0 * (((b - r) / delta) + 2.0);
        }
        else {
            hue = 60.0 * (((r - g) / delta) + 4.0);
        }
    }

    if (hue < 0.0) {
        hue += 360.0;
    }

    const double saturation = maximum <= 0.0001 ? 0.0 : delta / maximum;

    if (saturation < 0.36) {
        return 0;
    }

    // Broad color families, not exact object recognition:
    // yellow flowers / yellow objects, blue platforms, green vegetation.
    if (hue >= 28.0 && hue <= 70.0 && maximum > 0.38) {
        return 1;
    }
    if (hue >= 190.0 && hue <= 260.0 && maximum > 0.25) {
        return 2;
    }
    if (hue >= 75.0 && hue <= 165.0 && maximum > 0.25) {
        return 3;
    }

    return 0;
}

static void ScanSceneLandmarks() {
    if (!g_frameReady || !g_previewBits || g_width <= 0 || g_height <= 0) {
        return;
    }

    const ULONGLONG started = GetTickCount64();
    const int columns = (g_width + SCENE_SCAN_STEP - 1) / SCENE_SCAN_STEP;
    const int rows = (g_height + SCENE_SCAN_STEP - 1) / SCENE_SCAN_STEP;

    if (columns <= 0 || rows <= 0) {
        return;
    }

    const size_t cellCount = static_cast<size_t>(columns) * rows;
    std::vector<uint8_t> labels(cellCount, 0);
    std::vector<uint8_t> visited(cellCount, 0);

    for (int gy = 0; gy < rows; ++gy) {
        const int py = std::min(g_height - 1, gy * SCENE_SCAN_STEP + SCENE_SCAN_STEP / 2);
        for (int gx = 0; gx < columns; ++gx) {
            const int px = std::min(g_width - 1, gx * SCENE_SCAN_STEP + SCENE_SCAN_STEP / 2);
            labels[static_cast<size_t>(gy) * columns + gx] = ClassifyScenePixel(px, py);
        }
    }

    std::vector<int> pending;
    pending.reserve(2048);

    std::vector<LandmarkBox> found;
    found.reserve(32);

    const int minimumArea[4] = { 0, 3, 7, 10 };
    const int maximumArea = static_cast<int>(cellCount * 0.35);

    for (int gy = 0; gy < rows; ++gy) {
        for (int gx = 0; gx < columns; ++gx) {
            const size_t seed = static_cast<size_t>(gy) * columns + gx;
            const uint8_t kind = labels[seed];

            if (kind == 0 || visited[seed]) {
                continue;
            }

            pending.clear();
            pending.push_back(static_cast<int>(seed));
            visited[seed] = 1;

            int area = 0;
            int minX = gx;
            int minY = gy;
            int maxX = gx;
            int maxY = gy;

            while (!pending.empty()) {
                const int current = pending.back();
                pending.pop_back();

                const int cx = current % columns;
                const int cy = current / columns;

                ++area;
                minX = std::min(minX, cx);
                minY = std::min(minY, cy);
                maxX = std::max(maxX, cx);
                maxY = std::max(maxY, cy);

                const int neighbors[4] = {
                    cx > 0 ? current - 1 : -1,
                    cx + 1 < columns ? current + 1 : -1,
                    cy > 0 ? current - columns : -1,
                    cy + 1 < rows ? current + columns : -1
                };

                for (int next : neighbors) {
                    if (next < 0) {
                        continue;
                    }

                    const size_t nextIndex = static_cast<size_t>(next);
                    if (!visited[nextIndex] && labels[nextIndex] == kind) {
                        visited[nextIndex] = 1;
                        pending.push_back(next);
                    }
                }
            }

            if (area < minimumArea[kind] || area > maximumArea) {
                continue;
            }

            LandmarkBox box{};
            box.left = minX * SCENE_SCAN_STEP;
            box.top = minY * SCENE_SCAN_STEP;
            box.right = std::min(g_width, (maxX + 1) * SCENE_SCAN_STEP);
            box.bottom = std::min(g_height, (maxY + 1) * SCENE_SCAN_STEP);
            box.kind = kind;
            box.area = area;
            found.push_back(box);
        }
    }

    // Keep only a few largest regions per color to avoid clutter from HUD pixels.
    std::stable_sort(found.begin(), found.end(),
        [](const LandmarkBox& a, const LandmarkBox& b) {
            if (a.kind != b.kind) {
                return a.kind < b.kind;
            }
            return a.area > b.area;
        });

    g_landmarks.clear();
    int kept[4] = { 0, 0, 0, 0 };

    for (const auto& box : found) {
        if (box.kind < 1 || box.kind > 3 || kept[box.kind] >= 6) {
            continue;
        }

        g_landmarks.push_back(box);
        ++kept[box.kind];
    }

    g_sceneScanMs = static_cast<DWORD>(GetTickCount64() - started);
    g_lastSceneScan = GetTickCount64();

}

static PreviewRect GetPreviewRect(HWND hwnd) {
    RECT client{};
    GetClientRect(hwnd, &client);

    PreviewRect area{
        18,
        68,
        client.right - 18,
        client.bottom - 18
    };

    if (g_width <= 0 || g_height <= 0) {
        return area;
    }

    const int boxW = area.right - area.left;
    const int boxH = area.bottom - area.top;

    const double scale = std::min(
        static_cast<double>(boxW) / g_width,
        static_cast<double>(boxH) / g_height
    );

    const int drawW = static_cast<int>(g_width * scale);
    const int drawH = static_cast<int>(g_height * scale);

    const int x = area.left + (boxW - drawW) / 2;
    const int y = area.top + (boxH - drawH) / 2;

    return {
        x,
        y,
        x + drawW,
        y + drawH
    };
}

static bool ClientToImage(
    HWND hwnd,
    int clientX,
    int clientY,
    int& imageX,
    int& imageY
) {
    if (
        !g_frameReady ||
        g_width <= 0 ||
        g_height <= 0
    ) {
        return false;
    }

    const PreviewRect rect = GetPreviewRect(hwnd);

    if (
        clientX < rect.left ||
        clientX >= rect.right ||
        clientY < rect.top ||
        clientY >= rect.bottom
    ) {
        return false;
    }

    const double scaleX =
        static_cast<double>(g_width) /
        (rect.right - rect.left);

    const double scaleY =
        static_cast<double>(g_height) /
        (rect.bottom - rect.top);

    imageX = static_cast<int>(
        (clientX - rect.left) * scaleX
    );

    imageY = static_cast<int>(
        (clientY - rect.top) * scaleY
    );

    imageX = std::clamp(imageX, 0, g_width - 1);
    imageY = std::clamp(imageY, 0, g_height - 1);

    return true;
}

static void ImageToClient(
    HWND hwnd,
    int imageX,
    int imageY,
    int& clientX,
    int& clientY
) {
    const PreviewRect rect = GetPreviewRect(hwnd);

    const double scaleX =
        static_cast<double>(rect.right - rect.left) /
        g_width;

    const double scaleY =
        static_cast<double>(rect.bottom - rect.top) /
        g_height;

    clientX = rect.left + static_cast<int>(imageX * scaleX);
    clientY = rect.top + static_cast<int>(imageY * scaleY);
}


static void DrawOcrOverlay(HWND hwnd, HDC hdc) {
    if (!g_frameReady) {
        return;
    }

    std::vector<OcrOverlayLine> lines;
    std::vector<HudSignal> signals;
    std::vector<ConsumableState> consumableStates;
    LoadoutSnapshot loadoutSnapshot;
    KeybindSnapshot keybindSnapshot;
    ULONGLONG lastResult = 0;
    DWORD lastMs = 0;
    int imageWidth = 0;
    int imageHeight = 0;

    {
        std::lock_guard<std::mutex> lock(g_ocrResultsMutex);
        lines = g_ocrLines;
        signals = g_hudSignals;
        consumableStates = g_consumableStates;
        loadoutSnapshot = g_loadoutSnapshot;
        keybindSnapshot = g_keybindSnapshot;
        lastResult = g_ocrLastResult;
        lastMs = g_ocrLastMs;
        imageWidth = g_ocrImageWidth;
        imageHeight = g_ocrImageHeight;
    }

    size_t hpCount = 0;
    size_t stableHpCount = 0;
    size_t playerHpCount = 0;
    size_t bossHpCount = 0;
    size_t unknownHpCount = 0;
    size_t levelCount = 0;
    size_t tpCount = 0;
    size_t cooldownCount = 0;
    size_t buffCount = 0;
    size_t consumableCount = 0;
    size_t loadoutCount = 0;
    size_t itemSetCount = 0;
    size_t armorSetCount = 0;
    size_t loadoutSlotCount = 0;
    size_t weaponSlotCount = 0;
    size_t armorSlotCount = 0;
    size_t equippedCount = 0;
    size_t emptySlotCount = 0;
    size_t bossNameCount = 0;
    size_t stableBossNameCount = 0;
    size_t itemReadyCandidates = 0;
    size_t itemCooldownCandidates = 0;
    size_t itemUnstableCandidates = 0;
    size_t liveItemRows = 0;
    size_t cachedItemRows = 0;
    size_t weaponEntryCount = 0;
    size_t armorEntryCount = 0;
    size_t genericEntryCount = 0;
    size_t stableEntryCount = 0;
    size_t activeSetCandidates = 0;

    for (const auto& row : loadoutSnapshot.rows) {
        if (row.activeCandidate &&
            (row.kind == LoadoutRowKind::SetSelector ||
             row.kind == LoadoutRowKind::ItemSetSection ||
             row.kind == LoadoutRowKind::ArmorSetSection)) {
            ++activeSetCandidates;
        }
        if (row.kind == LoadoutRowKind::WeaponEntryCandidate) ++weaponEntryCount;
        else if (row.kind == LoadoutRowKind::ArmorEntryCandidate) ++armorEntryCount;
        else if (row.kind == LoadoutRowKind::UnknownEntryCandidate) ++genericEntryCount;
        if (row.stableFrames >= 2 &&
            (row.kind == LoadoutRowKind::WeaponEntryCandidate ||
             row.kind == LoadoutRowKind::ArmorEntryCandidate ||
             row.kind == LoadoutRowKind::UnknownEntryCandidate)) {
            ++stableEntryCount;
        }
    }

    for (const auto& item : consumableStates) {
        if (item.visibleThisScan) ++liveItemRows;
        else ++cachedItemRows;

        if (item.stableFrames < 2) {
            ++itemUnstableCandidates;
        }
        else if (item.availability == ConsumableAvailability::ReadyCandidate) {
            ++itemReadyCandidates;
        }
        else if (item.availability == ConsumableAvailability::CooldownCandidate) {
            ++itemCooldownCandidates;
        }
    }

    for (const auto& signal : signals) {
        switch (signal.kind) {
        case HudSignalKind::Hp:
            ++hpCount;
            if (signal.stableFrames >= 2) ++stableHpCount;
            if (signal.hpSubject == HpSignalSubject::Player) ++playerHpCount;
            else if (signal.hpSubject == HpSignalSubject::Boss) ++bossHpCount;
            else ++unknownHpCount;
            break;
        case HudSignalKind::Level: ++levelCount; break;
        case HudSignalKind::Tp: ++tpCount; break;
        case HudSignalKind::Cooldown: ++cooldownCount; break;
        case HudSignalKind::Buff: ++buffCount; break;
        case HudSignalKind::Consumable: ++consumableCount; break;
        case HudSignalKind::Loadout: ++loadoutCount; break;
        case HudSignalKind::ItemSet: ++itemSetCount; break;
        case HudSignalKind::ArmorSet: ++armorSetCount; break;
        case HudSignalKind::LoadoutSlot: ++loadoutSlotCount; break;
        case HudSignalKind::WeaponSlot: ++weaponSlotCount; break;
        case HudSignalKind::ArmorSlot: ++armorSlotCount; break;
        case HudSignalKind::Equipped: ++equippedCount; break;
        case HudSignalKind::EmptySlot: ++emptySlotCount; break;
        case HudSignalKind::BossName:
            ++bossNameCount;
            if (signal.stableFrames >= 3) ++stableBossNameCount;
            break;
        }
    }

    const FoodPlan foodPlan = BuildFoodPlan(signals, consumableStates);

    const PreviewRect preview = GetPreviewRect(hwnd);
    wchar_t info[340]{};

    if (g_ocrFailed.load() && !g_ocrReady.load()) {
        wcscpy_s(info, L"WINDOW OCR: unavailable (install a Windows OCR language)");
    }
    else if (!g_ocrReady.load()) {
        wcscpy_s(info, L"WINDOW OCR: starting...");
    }
    else if (lastResult == 0) {
        wcscpy_s(info, L"WINDOW OCR: waiting for first text scan...");
    }
    else {
        const ULONGLONG ageSeconds =
            (GetTickCount64() - lastResult) / 1000;
        swprintf_s(
            info,
            L"OCR %zu | HP %zu stable %zu [P%zu B%zu ?%zu] | BOSSES %zu/%zu | LV %zu TP %zu CD %zu BUFF %zu FOOD %zu | LOADOUT %zu SLOTS %zu | W %zu A %zu EQ %zu EMPTY %zu | %lu ms | %llu s",
            lines.size(),
            hpCount,
            stableHpCount,
            playerHpCount,
            bossHpCount,
            unknownHpCount,
            bossNameCount,
            stableBossNameCount,
            levelCount,
            tpCount,
            cooldownCount,
            buffCount,
            consumableCount,
            loadoutCount,
            loadoutSlotCount,
            weaponSlotCount,
            armorSlotCount,
            equippedCount,
            emptySlotCount,
            static_cast<unsigned long>(lastMs),
            static_cast<unsigned long long>(ageSeconds)
        );
    }

    const int oldMode = SetBkMode(hdc, TRANSPARENT);
    const COLORREF oldColor = SetTextColor(hdc, RGB(255, 218, 110));
    TextOutW(
        hdc,
        preview.left + 8,
        preview.top + 8,
        info,
        static_cast<int>(wcslen(info))
    );
    SetTextColor(hdc, oldColor);
    SetBkMode(hdc, oldMode);

    if (loadoutSnapshot.lastSeen != 0 &&
        GetTickCount64() - loadoutSnapshot.lastSeen <= LOADOUT_CACHE_TTL_MS) {
        wchar_t loadoutInfo[220]{};
        swprintf_s(
            loadoutInfo,
            loadoutSnapshot.visible
                ? L"LOADOUT MENU: %zu rows | weapon %zu | armor %zu | other %zu | stable %zu | active? %zu"
                : L"LAST LOADOUT: %zu rows | weapon %zu | armor %zu | other %zu | stable %zu | active? %zu",
            loadoutSnapshot.rows.size(),
            weaponEntryCount,
            armorEntryCount,
            genericEntryCount,
            stableEntryCount,
            activeSetCandidates
        );
        const COLORREF previousColor = SetTextColor(hdc, RGB(205, 175, 255));
        TextOutW(hdc, preview.left + 8, preview.top + 27,
            loadoutInfo, static_cast<int>(wcslen(loadoutInfo)));
        SetTextColor(hdc, previousColor);
    }

    if (!consumableStates.empty()) {
        wchar_t itemInfo[220]{};
        swprintf_s(
            itemInfo,
            L"FOOD STATES: live %zu | saved %zu | ready? %zu | cooldown? %zu | new %zu",
            liveItemRows,
            cachedItemRows,
            itemReadyCandidates,
            itemCooldownCandidates,
            itemUnstableCandidates
        );
        const COLORREF previousColor = SetTextColor(hdc, RGB(110, 225, 190));
        TextOutW(hdc, preview.left + 8, preview.top + 65,
            itemInfo, static_cast<int>(wcslen(itemInfo)));
        SetTextColor(hdc, previousColor);
    }

    const std::wstring foodPlanText = FoodPlanLabel(foodPlan);
    const COLORREF foodPlanColor = SetTextColor(hdc, RGB(110, 225, 190));
    TextOutW(hdc, preview.left + 8, preview.top + 84,
        foodPlanText.c_str(), static_cast<int>(foodPlanText.size()));
    SetTextColor(hdc, foodPlanColor);

    if (keybindSnapshot.lastSeen != 0 &&
        GetTickCount64() - keybindSnapshot.lastSeen <= KEYBIND_CACHE_TTL_MS) {
        size_t skillKeys = 0, specialKeys = 0, foodKeys = 0, itemKeys = 0;
        for (const auto& binding : keybindSnapshot.bindings) {
            switch (binding.kind) {
            case KeybindActionKind::Skill: ++skillKeys; break;
            case KeybindActionKind::Special: ++specialKeys; break;
            case KeybindActionKind::Food: ++foodKeys; break;
            case KeybindActionKind::Item: ++itemKeys; break;
            default: break;
            }
        }
        wchar_t keyInfo[200]{};
        swprintf_s(keyInfo,
            keybindSnapshot.visible
                ? L"KEYBINDS MENU: %zu read | skills %zu | specials %zu | food %zu | items %zu"
                : L"KEYBINDS SAVED: %zu read | skills %zu | specials %zu | food %zu | items %zu",
            keybindSnapshot.bindings.size(), skillKeys, specialKeys, foodKeys, itemKeys);
        const COLORREF previousColor = SetTextColor(hdc, RGB(140, 215, 255));
        TextOutW(hdc, preview.left + 8, preview.top + 46,
            keyInfo, static_cast<int>(wcslen(keyInfo)));
        SetTextColor(hdc, previousColor);
    }

    if (lastResult == 0 ||
        GetTickCount64() - lastResult > 6000 ||
        imageWidth != g_width ||
        imageHeight != g_height) {
        return;
    }

    const int labelMode = SetBkMode(hdc, TRANSPARENT);
    const COLORREF originalTextColor = GetTextColor(hdc);

    for (const auto& line : lines) {
        int x1 = 0, y1 = 0, x2 = 0, y2 = 0;
        ImageToClient(hwnd, line.left, line.top, x1, y1);
        ImageToClient(hwnd, line.right, line.bottom, x2, y2);

        const HudSignal* signal = FindHudSignalForLine(line, signals);
        const LoadoutRow* loadoutRow = FindLoadoutRowForLine(line, loadoutSnapshot.rows);
        const KeybindBinding* keybind = FindKeybindForLine(line, keybindSnapshot.bindings);
        const ConsumableState* itemState =
            FindConsumableStateForLine(line, consumableStates);
        const COLORREF color = itemState
            ? (itemState->availability == ConsumableAvailability::CooldownCandidate
                ? RGB(255, 95, 95) : RGB(110, 235, 155))
            : (keybind
                ? RGB(140, 215, 255)
                : (loadoutRow
                    ? LoadoutRowColor(loadoutRow->kind, loadoutRow->activeCandidate)
                    : (signal
                        ? HudSignalColor(signal->kind)
                        : (line.redTextCandidate ? RGB(255, 95, 95) : RGB(255, 190, 40)))));

        HPEN pen = CreatePen(PS_DOT, signal ? 2 : 1, color);
        HGDIOBJ oldPen = SelectObject(hdc, pen);
        HGDIOBJ oldBrush = SelectObject(hdc, GetStockObject(HOLLOW_BRUSH));
        Rectangle(hdc, x1, y1, x2, y2);
        SelectObject(hdc, oldBrush);
        SelectObject(hdc, oldPen);
        DeleteObject(pen);

        const int labelY = y1 > preview.top + 22 ? y1 - 17 : y2 + 1;
        SetTextColor(hdc, color);

        std::wstring displayText;
        if (line.redTextCandidate && !signal) {
            displayText = L"RED TEXT? ";
        }
        if (itemState) {
            displayText = ConsumableStateLabel(*itemState);
            displayText += L" | ";
        }
        else if (keybind) {
            displayText = KeybindLabel(*keybind);
            displayText += L" | ";
        }
        else if (loadoutRow) {
            displayText = LoadoutRowLabel(*loadoutRow);
            displayText += L" | ";
        }
        else if (signal) {
            displayText = HudSignalLabel(*signal);
            displayText += L" | ";
        }
        displayText += line.text;

        TextOutW(
            hdc,
            x1,
            labelY,
            displayText.c_str(),
            static_cast<int>(displayText.size())
        );
    }

    SetTextColor(hdc, originalTextColor);
    SetBkMode(hdc, labelMode);
}

static void PollCapture(HWND window) {
    if (!g_captureStarted || !g_framePool) {
        if (!g_target || !IsWindow(g_target)) {
            HWND found = FindRobloxWindow();

            if (found) {
                StartCapture(found);
            }
            else {
                SetStatus(L"Roblox not found. Open the game.");
            }
        }

        return;
    }

    try {
        auto frame = g_framePool.TryGetNextFrame();

        if (!frame) {
            return;
        }

        auto size = frame.ContentSize();

        if (size.Width <= 0 || size.Height <= 0) {
            return;
        }

        auto access =
            frame.Surface().as<
                ::Windows::Graphics::DirectX::Direct3D11::
                IDirect3DDxgiInterfaceAccess
            >();

        winrt::com_ptr<ID3D11Texture2D> texture;

        winrt::check_hresult(
            access->GetInterface(
                __uuidof(ID3D11Texture2D),
                texture.put_void()
            )
        );

        D3D11_TEXTURE2D_DESC desc{};
        texture->GetDesc(&desc);

        if (
            !EnsureStagingTexture(desc) ||
            !EnsurePreviewBitmap(
                static_cast<int>(desc.Width),
                static_cast<int>(desc.Height)
            )
        ) {
            SetStatus(L"Could not allocate frame buffer.");
            return;
        }

        g_d3dContext->CopyResource(
            g_staging,
            texture.get()
        );

        D3D11_MAPPED_SUBRESOURCE mapped{};

        HRESULT hr = g_d3dContext->Map(
            g_staging,
            0,
            D3D11_MAP_READ,
            0,
            &mapped
        );

        if (FAILED(hr)) {
            return;
        }

        auto* dst =
            static_cast<unsigned char*>(g_previewBits);

        auto* src =
            static_cast<unsigned char*>(mapped.pData);

        const size_t rowBytes =
            static_cast<size_t>(desc.Width) * 4;

        for (UINT y = 0; y < desc.Height; ++y) {
            std::memcpy(
                dst + static_cast<size_t>(y) * rowBytes,
                src + static_cast<size_t>(y) * mapped.RowPitch,
                rowBytes
            );
        }

        g_d3dContext->Unmap(g_staging, 0);

        g_frameReady = true;

        SubmitOcrFrame();

        if (g_showLandmarks && GetTickCount64() - g_lastSceneScan >= 150) {
            ScanSceneLandmarks();
        }

        if (g_showPlayerCandidate &&
            GetTickCount64() - g_lastPlayerScan >= PLAYER_SCAN_INTERVAL_MS) {
            ScanPlayerCandidate();
        }

        SubmitCharacterFrame();
        UpdateCharacterDetectorStatus();

        if (g_tracking && !g_selecting) {
            TrackPlayer();
        }

        InvalidateRect(window, nullptr, FALSE);
    }
    catch (winrt::hresult_error const& e) {
        std::wstring message = L"Frame capture error: ";
        message += e.message().c_str();

        SetStatus(message.c_str());
    }
    catch (...) {
        SetStatus(L"Could not read the captured frame.");
    }
}

static void DrawTrackingOverlay(
    HWND hwnd,
    HDC hdc
) {
    if (!g_frameReady) {
        return;
    }

    if (g_tracking && g_trackValid) {
        int x1 = 0;
        int y1 = 0;
        int x2 = 0;
        int y2 = 0;

        ImageToClient(
            hwnd,
            g_trackX,
            g_trackY,
            x1,
            y1
        );

        ImageToClient(
            hwnd,
            g_trackX + g_templateW,
            g_trackY + g_templateH,
            x2,
            y2
        );

        HPEN pen = CreatePen(
            PS_SOLID,
            3,
            RGB(40, 240, 90)
        );

        HGDIOBJ oldPen = SelectObject(hdc, pen);

        HGDIOBJ oldBrush = SelectObject(
            hdc,
            GetStockObject(HOLLOW_BRUSH)
        );

        Rectangle(hdc, x1, y1, x2, y2);

        SelectObject(hdc, oldBrush);
        SelectObject(hdc, oldPen);

        DeleteObject(pen);

        const int centerX = (x1 + x2) / 2;
        const int centerY = (y1 + y2) / 2;

        HPEN crossPen = CreatePen(
            PS_SOLID,
            2,
            RGB(255, 220, 40)
        );

        oldPen = SelectObject(hdc, crossPen);

        MoveToEx(
            hdc,
            centerX - 10,
            centerY,
            nullptr
        );

        LineTo(
            hdc,
            centerX + 10,
            centerY
        );

        MoveToEx(
            hdc,
            centerX,
            centerY - 10,
            nullptr
        );

        LineTo(
            hdc,
            centerX,
            centerY + 10
        );

        SelectObject(hdc, oldPen);
        DeleteObject(crossPen);
    }

    if (g_selecting) {
        int x1 = 0;
        int y1 = 0;
        int x2 = 0;
        int y2 = 0;

        ImageToClient(
            hwnd,
            g_selectStartX,
            g_selectStartY,
            x1,
            y1
        );

        ImageToClient(
            hwnd,
            g_selectEndX,
            g_selectEndY,
            x2,
            y2
        );

        HPEN pen = CreatePen(
            PS_DASH,
            2,
            RGB(255, 220, 40)
        );

        HGDIOBJ oldPen = SelectObject(hdc, pen);

        HGDIOBJ oldBrush = SelectObject(
            hdc,
            GetStockObject(HOLLOW_BRUSH)
        );

        Rectangle(hdc, x1, y1, x2, y2);

        SelectObject(hdc, oldBrush);
        SelectObject(hdc, oldPen);

        DeleteObject(pen);
    }
}

static void DrawLandmarkOverlay(HWND hwnd, HDC hdc) {
    if (!g_showLandmarks) {
        return;
    }

    const int colors[4] = {
        RGB(255, 255, 255),
        RGB(255, 215, 40),
        RGB(70, 160, 255),
        RGB(70, 220, 120)
    };

    const wchar_t* labels[4] = {
        L"",
        L"YELLOW",
        L"BLUE",
        L"GREEN"
    };

    const int oldMode = SetBkMode(hdc, TRANSPARENT);

    for (const auto& box : g_landmarks) {
        if (box.kind < 1 || box.kind > 3) {
            continue;
        }

        int x1 = 0, y1 = 0, x2 = 0, y2 = 0;
        ImageToClient(hwnd, box.left, box.top, x1, y1);
        ImageToClient(hwnd, box.right, box.bottom, x2, y2);

        HPEN pen = CreatePen(PS_SOLID, 2, colors[box.kind]);
        HGDIOBJ oldPen = SelectObject(hdc, pen);
        HGDIOBJ oldBrush = SelectObject(hdc, GetStockObject(HOLLOW_BRUSH));

        Rectangle(hdc, x1, y1, x2, y2);

        SelectObject(hdc, oldBrush);
        SelectObject(hdc, oldPen);
        DeleteObject(pen);

        SetTextColor(hdc, colors[box.kind]);
        TextOutW(hdc, x1 + 2, std::max(0, y1 - 16), labels[box.kind],
            static_cast<int>(wcslen(labels[box.kind])));
    }

    SetBkMode(hdc, oldMode);
}

static void DrawPlayerCandidateOverlay(HWND hwnd, HDC hdc) {
    if (!g_showPlayerCandidate ||
        !g_playerCandidate.valid ||
        g_playerCandidateStableFrames < 2 ||
        g_playerCandidate.score < 0.50) {
        return;
    }

    int x1 = 0, y1 = 0, x2 = 0, y2 = 0;
    ImageToClient(hwnd, g_playerCandidate.left, g_playerCandidate.top, x1, y1);
    ImageToClient(hwnd, g_playerCandidate.right, g_playerCandidate.bottom, x2, y2);

    HPEN pen = CreatePen(PS_SOLID, 3, RGB(255, 150, 35));
    HGDIOBJ oldPen = SelectObject(hdc, pen);
    HGDIOBJ oldBrush = SelectObject(hdc, GetStockObject(HOLLOW_BRUSH));

    Rectangle(hdc, x1, y1, x2, y2);

    SelectObject(hdc, oldBrush);
    SelectObject(hdc, oldPen);
    DeleteObject(pen);

    wchar_t label[128]{};
    swprintf_s(label, L"PLAYER CANDIDATE? %.2f", g_playerCandidate.score);

    const int oldMode = SetBkMode(hdc, TRANSPARENT);
    const COLORREF oldColor = SetTextColor(hdc, RGB(255, 170, 70));
    TextOutW(hdc, x1 + 2, std::max(0, y1 - 18), label,
        static_cast<int>(wcslen(label)));
    SetTextColor(hdc, oldColor);
    SetBkMode(hdc, oldMode);
}


// Stage 5: choose a visual target candidate from non-player character detections.
// This is intentionally diagnostic-only: the detector class is generic and does
// not prove that a detected rig is a boss. No input is sent from this code.
static bool SelectTargetCandidate(CharacterDetection& selected, float& score, int& stableFrames) {
    std::lock_guard<std::mutex> lock(g_characterResultsMutex);
    if (!g_targetCandidateValid || g_targetCandidateStableFrames < 3)
        return false;
    selected = g_targetCandidate;
    score = g_targetCandidateScore;
    stableFrames = g_targetCandidateStableFrames;
    return true;
}

static void DrawCharacterDetections(HWND hwnd, HDC hdc) {
    if (!g_detectorReady.load() || !g_frameReady) {
        return;
    }

    std::vector<CharacterDetection> detections;

    {
        std::lock_guard<std::mutex> lock(g_characterResultsMutex);
        detections = g_characterDetections;
    }

    for (const auto& box : detections) {
        int x1 = 0, y1 = 0, x2 = 0, y2 = 0;

        ImageToClient(hwnd, box.left, box.top, x1, y1);
        ImageToClient(hwnd, box.right, box.bottom, x2, y2);

        const COLORREF color = box.likelyLocalPlayer
            ? RGB(40, 245, 90)
            : RGB(50, 190, 255);

        HPEN pen = CreatePen(PS_SOLID, box.likelyLocalPlayer ? 3 : 2, color);
        HGDIOBJ oldPen = SelectObject(hdc, pen);
        HGDIOBJ oldBrush = SelectObject(hdc, GetStockObject(HOLLOW_BRUSH));

        Rectangle(hdc, x1, y1, x2, y2);

        SelectObject(hdc, oldBrush);
        SelectObject(hdc, oldPen);
        DeleteObject(pen);

        wchar_t label[96]{};

        if (box.likelyLocalPlayer) {
            swprintf_s(label, L"LIKELY PLAYER? %.2f", box.confidence);
        }
        else {
            swprintf_s(label, L"CHARACTER %.2f", box.confidence);
        }

        const int oldMode = SetBkMode(hdc, TRANSPARENT);
        const COLORREF oldColor = SetTextColor(hdc, color);

        TextOutW(
            hdc,
            x1 + 2,
            std::max(0, y1 - 18),
            label,
            static_cast<int>(wcslen(label))
        );

        SetTextColor(hdc, oldColor);
        SetBkMode(hdc, oldMode);
    }

    CharacterDetection target{};
    float targetScore = 0.0f;
    int stableFrames = 0;
    if (SelectTargetCandidate(target, targetScore, stableFrames)) {
        int x1 = 0, y1 = 0, x2 = 0, y2 = 0;
        ImageToClient(hwnd, target.left, target.top, x1, y1);
        ImageToClient(hwnd, target.right, target.bottom, x2, y2);

        HPEN targetPen = CreatePen(PS_SOLID, 3, RGB(235, 80, 220));
        HGDIOBJ oldTargetPen = SelectObject(hdc, targetPen);
        HGDIOBJ oldTargetBrush = SelectObject(hdc, GetStockObject(HOLLOW_BRUSH));
        Rectangle(hdc, x1, y1, x2, y2);
        SelectObject(hdc, oldTargetBrush);
        SelectObject(hdc, oldTargetPen);
        DeleteObject(targetPen);

        wchar_t targetLabel[128]{};
        swprintf_s(targetLabel, L"STABLE CANDIDATE %.2f | %d frames | NOT BOSS VERIFIED", targetScore, stableFrames);
        const int oldMode = SetBkMode(hdc, TRANSPARENT);
        const COLORREF oldColor = SetTextColor(hdc, RGB(255, 110, 235));
        TextOutW(hdc, x1 + 2, std::max(0, y1 - 36), targetLabel,
            static_cast<int>(wcslen(targetLabel)));
        SetTextColor(hdc, oldColor);
        SetBkMode(hdc, oldMode);
    }
}

static void PaintPreview(
    HWND hwnd,
    HDC hdc
) {
    RECT client{};
    GetClientRect(hwnd, &client);

    RECT area{
        18,
        68,
        client.right - 18,
        client.bottom - 18
    };

    HBRUSH bg = CreateSolidBrush(
        RGB(22, 25, 31)
    );

    FillRect(hdc, &area, bg);

    DeleteObject(bg);

    if (
        g_frameReady &&
        g_previewBitmap &&
        g_width > 0 &&
        g_height > 0
    ) {
        const PreviewRect rect = GetPreviewRect(hwnd);

        HDC mem = CreateCompatibleDC(hdc);

        HBITMAP old =
            static_cast<HBITMAP>(
                SelectObject(mem, g_previewBitmap)
            );

        SetStretchBltMode(hdc, HALFTONE);

        StretchBlt(
            hdc,
            rect.left,
            rect.top,
            rect.right - rect.left,
            rect.bottom - rect.top,
            mem,
            0,
            0,
            g_width,
            g_height,
            SRCCOPY
        );

        SelectObject(mem, old);
        DeleteDC(mem);

        DrawTrackingOverlay(hwnd, hdc);
        DrawCharacterDetections(hwnd, hdc);
        DrawLandmarkOverlay(hwnd, hdc);
        DrawPlayerCandidateOverlay(hwnd, hdc);
        DrawOcrOverlay(hwnd, hdc);
    }
    else {
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, RGB(225, 228, 235));

        DrawTextW(
            hdc,
            L"Waiting for a Roblox frame...",
            -1,
            &area,
            DT_CENTER | DT_VCENTER | DT_SINGLELINE
        );
    }
}

LRESULT CALLBACK WindowProc(
    HWND hwnd,
    UINT msg,
    WPARAM wp,
    LPARAM lp
) {
    switch (msg) {
    case WM_CREATE:
        g_status = CreateWindowW(
            L"STATIC",
            L"Searching for Roblox...",
            WS_CHILD | WS_VISIBLE,
            18,
            18,
            1000,
            28,
            hwnd,
            nullptr,
            nullptr,
            nullptr
        );

        SetTimer(hwnd, 1, 33, nullptr);

        return 0;

    case WM_TIMER:
        if (!g_captureStarted) {
            HWND found = FindRobloxWindow();

            if (found) {
                StartCapture(found);
            }
            else {
                SetStatus(L"Roblox not found. Open the game.");
            }
        }

        PollCapture(hwnd);

        return 0;

    case WM_LBUTTONDOWN: {
        int x = 0;
        int y = 0;

        if (
            ClientToImage(
                hwnd,
                MouseX(lp),
                MouseY(lp),
                x,
                y
            )
        ) {
            g_selecting = true;

            g_selectStartX = x;
            g_selectStartY = y;

            g_selectEndX = x;
            g_selectEndY = y;

            SetCapture(hwnd);

            SetStatus(
                L"Drag around the whole character, then release the mouse."
            );

            InvalidateRect(hwnd, nullptr, FALSE);
        }

        return 0;
    }

    case WM_MOUSEMOVE:
        if (g_selecting) {
            int x = 0;
            int y = 0;

            if (
                ClientToImage(
                    hwnd,
                    MouseX(lp),
                    MouseY(lp),
                    x,
                    y
                )
            ) {
                g_selectEndX = x;
                g_selectEndY = y;

                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }

        return 0;

    case WM_LBUTTONUP:
        if (g_selecting) {
            int x = 0;
            int y = 0;

            if (
                ClientToImage(
                    hwnd,
                    MouseX(lp),
                    MouseY(lp),
                    x,
                    y
                )
            ) {
                g_selectEndX = x;
                g_selectEndY = y;
            }

            g_selecting = false;

            ReleaseCapture();

            if (
                CreateTemplate(
                    g_selectStartX,
                    g_selectStartY,
                    g_selectEndX,
                    g_selectEndY
                )
            ) {
                SetStatus(
                    L"Player selected. Tracking started."
                );
            }

            InvalidateRect(hwnd, nullptr, FALSE);
        }

        return 0;

    case WM_KEYDOWN:
        if (wp == VK_F2) {
            g_showPlayerCandidate = !g_showPlayerCandidate;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        if (wp == VK_F1) {
            g_showLandmarks = !g_showLandmarks;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        if (wp == VK_ESCAPE) {
            ClearTracking();

            SetStatus(
                L"Tracking stopped. Drag around the character to select again."
            );

            InvalidateRect(hwnd, nullptr, FALSE);
        }

        return 0;

    case WM_PAINT: {
        PAINTSTRUCT ps{};

        HDC hdc = BeginPaint(hwnd, &ps);

        PaintPreview(hwnd, hdc);

        EndPaint(hwnd, &ps);

        return 0;
    }

    case WM_SIZE:
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;

    case WM_DESTROY:
        KillTimer(hwnd, 1);

        StopOcrWorker();
        StopCharacterDetector();
        StopCapture();

        if (g_d3dContext) {
            g_d3dContext->Release();
            g_d3dContext = nullptr;
        }

        if (g_d3dDevice) {
            g_d3dDevice->Release();
            g_d3dDevice = nullptr;
        }

        try {
            winrt::uninit_apartment();
        }
        catch (...) {
        }

        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProcW(
        hwnd,
        msg,
        wp,
        lp
    );
}

int WINAPI wWinMain(
    HINSTANCE instance,
    HINSTANCE,
    PWSTR,
    int show
) {
    try {
        winrt::init_apartment(
            winrt::apartment_type::multi_threaded
        );
    }
    catch (...) {
        MessageBoxW(
            nullptr,
            L"Could not initialize Windows Runtime.",
            L"USoul Vision",
            MB_ICONERROR
        );

        return 1;
    }

    WNDCLASSW wc{};

    wc.lpfnWndProc = WindowProc;
    wc.hInstance = instance;
    wc.lpszClassName = L"USoulVisionAutoVision";

    wc.hCursor = LoadCursorW(
        nullptr,
        MAKEINTRESOURCEW(32512)
    );

    wc.hbrBackground =
        reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);

    if (!RegisterClassW(&wc)) {
        winrt::uninit_apartment();
        return 1;
    }

    HWND hwnd = CreateWindowW(
        L"USoulVisionAutoVision",
        L"USoul Vision - Automatic Roblox Character Vision",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        1100,
        760,
        nullptr,
        nullptr,
        instance,
        nullptr
    );

    if (!hwnd) {
        winrt::uninit_apartment();
        return 1;
    }

    ShowWindow(hwnd, show);
    UpdateWindow(hwnd);

    StartOcrWorker();

    if (InitializeCharacterDetector()) {
        StartCharacterDetectorWorker();
        SetStatus(L"Roblox character model loaded. Waiting for a captured game frame...");
    }

    MSG msg{};

    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    return static_cast<int>(msg.wParam);
}
