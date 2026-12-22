#include <windows.h>
#include <tlhelp32.h>
#include "mod/MyMod.h"

#include <array>
#include <bit>
#include <numeric>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <Windows.h>
#include <wincrypt.h>
#pragma comment(lib, "advapi32.lib")
#include <shellapi.h>
#include <winhttp.h>

#include <objbase.h>
#include <unknwn.h>
#ifndef interface
#define interface struct
#endif
#include "third_party/WebView2.h"
#include <intrin.h>
#include <cwctype>

#include <fmt/format.h>
#include <fmt/ranges.h>

#include "ll/api/memory/Hook.h"
#include "ll/api/thread/ClientThreadExecutor.h"
#include "ll/api/memory/Memory.h"
#include "ll/api/mod/RegisterHelper.h"
#include "ll/api/service/TargetedBedrock.h"
#include "ll/api/utils/StacktraceUtils.h"
#include "mc/deps/json/Reader.h"
#include "mc/deps/json/Value.h"
#include "mc/world/level/storage/db_helpers/Category.h"
#include "mc/world/level/storage/LevelStorage.h"
#include "mc/client/renderer/screen/MinecraftUIRenderContext.h"
#include "mc/client/game/ClientInstance.h"
#include "mc/client/options/IOptionRegistry.h"
#include "mc/options/option_types/OptionID.h"
#include "mc/certificates/identity/PlayerAuthenticationType.h"
#include "mc/certificates/identity/RawGameServerToken.h"
#include "mc/client/game/ClientInstanceArguments.h"
#include "mc/client/game/IClientInstance.h"
#include "mc/client/options/IOptionRegistry.h"
#include "mc/deps/renderer/ViewportInfo.h"
#include "mc/common/Globals.h"
#include "mc/client/game/IMinecraftGame.h"
#include "mc/client/input/ClientInputHandler.h"
#include "mc/client/input/MinecraftInputHandler.h"
#include "mc/deps/application/gamecore/Platform_GameCore.h"
#include "mc/deps/entry/src_gamecore/input/GameCorePlayerInput.h"
#include "mc/gamecore/AppPlatform_GameCore.h"
#include "mc/gamecore/GameControllerHandler_GameCore.h"
#include "mc/deps/input/InputHandler.h"
#include "mc/locale/I18n.h"
#include "mc/locale/Localization.h"
#include "mc/deps/core/math/Color.h"
#include "mc/network/LoopbackPacketSender.h"
#include "mc/network/ServerNetworkHandler.h"
#include "mc/server/ServerPlayer.h"
#include "mc/client/gui/GuiData.h"
#include "mc/client/gui/oreui/Scene.h"
#include "mc/client/gui/screens/SceneStack.h"
#include "mc/client/gui/screens/ScreenView.h"
#include "mod/Overlay.h"
#include "mod/Pads.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/packet/TextPacket.h"
#include "mc/world/level/GameType.h"
#include "mc/client/gui/screens/controllers/PauseScreenController.h"
#include "mc/client/gui/screens/models/PauseScreenModel.h"
#include "mc/client/gui/ViewRequest.h"
#include "mc/deps/core/string/StringHash.h"
#include "mc/client/gui/screens/interfaces/ISceneStack.h"
#include "mc/client/gui/screens/AbstractScene.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/level/Level.h"
#include "ll/api/service/Bedrock.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/deps/application/AppPlatform.h"
#include "mc/client/renderer/game/GameRenderer.h"
#include "mc/client/renderer/game/LevelRenderer.h"
#include "mc/client/renderer/game/LevelRendererCamera.h"
#include "mc/options/option_types/IntOption.h"

namespace my_mod {

// LeviLamina exports no addresses for these PC overrides in this game build,
// so each one is read from the live object's vtable and hooked there.
// Patch the vtable entry, not the function body: on PC allowSplitScreen is a plain "return false" that the
// linker folded with ~1500 other functions, so hooking its code changed unrelated game behaviour.
struct Hooked {
    ll::memory::FuncPtr* slot;
    ll::memory::FuncPtr  original;
};
static std::vector<Hooked> gHooks;

// LeviLamina's own log file is not written in this setup, so keep our own next to the mod.
// One stream for all note() instantiations; a static inside the template would reopen (and truncate) per type.
static void writeLine(std::string const& line) {
    static std::mutex m;
    std::lock_guard   lock(m);
    auto&       self = MyMod::getInstance().getSelf();
    static auto out  = [&] {
        // the last run's log stays as splitscreen.prev.log: after a crash, that is the one to read
        std::error_code ignored;
        std::filesystem::rename(self.getModDir() / "splitscreen.log", self.getModDir() / "splitscreen.prev.log", ignored);
        return std::ofstream(self.getModDir() / "splitscreen.log", std::ios::trunc);
    }();
    self.getLogger().info("{}", line);
    out << line << std::endl;
}

template <class... Args>
static void note(fmt::format_string<Args...> f, Args&&... args) {
    writeLine(fmt::format(f, std::forward<Args>(args)...));
}
void noteText(std::string const& text) { writeLine(text); } // for the other source files
void hookAddress(void* target, void* detour, void** original) {
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(target), reinterpret_cast<ll::memory::FuncPtr>(detour),
                     reinterpret_cast<ll::memory::FuncPtr*>(original), ll::memory::HookPriority::Normal);
}

static uintptr_t gameBase() { return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)); }

// Per hooked function: its original, and the call sites already logged.
struct HookCfg {
    std::set<uintptr_t> seen;
    ll::memory::FuncPtr origin = nullptr;
};
static std::map<std::string, HookCfg> gCfg;

static uintptr_t gJoinFn = 0; // IMinecraftGame::isSplitscreenJoinEnabled, read from the game's vtable in enable()

// True if the code contains "test ..., 0x40000" (GameInputKindGamepad): the code that hands new gamepads to players.
static bool testsGamepadKind(uint8_t const* body, size_t n) {
    for (size_t p = 6; p + 4 <= n; ++p)
        if (std::memcmp(body + p, "\x00\x00\x04\x00", 4) == 0
            && (body[p - 2] == 0xF7 || body[p - 3] == 0xF7 || body[p - 6] == 0xF7))
            return true;
    return false;
}

// True if the code builds the std::function of SplitscreenJoinListener::registerInputHandlers ("press a button to
// join"). Found by RTTI name, which survives updates: the function loads a vtable whose _Target_type entry
// (slot 3, "lea rax,[type_info]; ret") returns a type whose name mentions SplitscreenJoinListener.
static bool buildsJoinListener(uint8_t const* body, size_t n) {
    auto mod   = gameBase();
    auto nt    = reinterpret_cast<IMAGE_NT_HEADERS const*>(mod + reinterpret_cast<IMAGE_DOS_HEADER const*>(mod)->e_lfanew);
    auto end   = mod + nt->OptionalHeader.SizeOfImage;
    auto inMod = [&](uintptr_t a, size_t len) { return a >= mod && a + len <= end; };
    for (size_t p = 0; p + 7 <= n; ++p) {
        // lea r64, [rip+disp32]
        if ((body[p] & 0xFB) != 0x48 || body[p + 1] != 0x8D || (body[p + 2] & 0xC7) != 0x05) continue;
        auto vt = reinterpret_cast<uintptr_t>(body + p + 7) + *reinterpret_cast<int32_t const*>(body + p + 3);
        if (!inMod(vt, 32)) continue;
        auto fn = reinterpret_cast<uintptr_t const*>(vt)[3];
        if (!inMod(fn, 8)) continue;
        auto c = reinterpret_cast<uint8_t const*>(fn);
        if (c[0] != 0x48 || c[1] != 0x8D || c[2] != 0x05 || c[7] != 0xC3) continue;
        auto ti = fn + 7 + *reinterpret_cast<int32_t const*>(c + 3);
        if (!inMod(ti + 16, 256)) continue;
        auto name = reinterpret_cast<char const*>(ti + 16);
        if (std::string_view(name, strnlen(name, 256)).find("@SplitscreenJoinListener@@") != std::string_view::npos)
            return true;
    }
    return false;
}

// Version-independent choice of which allowSplitScreen callers get "true": the splitscreen join check, the input
// setup that creates the "press a button to join" listener, and the GameInput code that would otherwise give every
// gamepad to player 1. Everything else keeps the PC answer,
// since forcing those callers broke the game.
static RUNTIME_FUNCTION* functionAt(uintptr_t addr, uintptr_t& begin) {
    DWORD64 base = 0;
    auto    fn   = RtlLookupFunctionEntry(addr, &base, nullptr);
    begin        = fn ? base + fn->BeginAddress : 0;
    return fn;
}

// The add-a-device-to-this-player function asks allowSplitScreen too, and "true" makes it refuse gamepads.
enum class AddPath { Direct, UserPlayer, FreeSlot };
// UserPlayer: its first use in the device callback, adding to the signed-in user's player (on PC every gamepad would
// land there). FreeSlot: the callback reusing a free player slot, e.g. for a reconnected controller.
static AddPath addPath(void* ret) {
    void* frames[24];
    auto  n = RtlCaptureStackBackTrace(0, 24, frames, nullptr);
    int   i = 0;
    while (i < n && frames[i] != ret) ++i;
    if (i + 1 >= n) return AddPath::Direct;
    auto      outer = reinterpret_cast<uintptr_t>(frames[i + 1]);
    static std::map<uintptr_t, AddPath> cache; // decide() holds the lock
    if (auto it = cache.find(outer); it != cache.end()) return it->second;
    uintptr_t inner = 0, caller = 0;
    auto      innerFn = functionAt(reinterpret_cast<uintptr_t>(ret), inner);
    auto      outerFn = functionAt(outer, caller);
    auto      path    = AddPath::Direct;
    if (innerFn && outerFn) {
        auto body = reinterpret_cast<uint8_t const*>(caller);
        auto size = outerFn->EndAddress - outerFn->BeginAddress;
        if (testsGamepadKind(body, size)) {
            uintptr_t firstCall = 0; // address after the first direct call to the inner function
            for (size_t p = 0; p + 5 <= size && !firstCall; ++p)
                if (body[p] == 0xE8 && caller + p + 5 + *reinterpret_cast<int32_t const*>(body + p + 1) == inner)
                    firstCall = caller + p + 5;
            if (firstCall) path = outer == firstCall ? AddPath::UserPlayer : AddPath::FreeSlot;
        }
    }
    return cache[outer] = path;
}

// The game's settings hide their split screen options (layout, HUD opacity, player names) on PC. Two callers ask:
// the settings' builder context (IBuilderContext::supportsSplitScreen, a small virtual function: its address is in a
// vtable) for the new settings, and the code that sets the old settings' "$can_splitscreen".
static std::pair<uintptr_t, uintptr_t> imageSection(char const* name) {
    auto base = gameBase();
    auto nt   = reinterpret_cast<IMAGE_NT_HEADERS const*>(base + reinterpret_cast<IMAGE_DOS_HEADER const*>(base)->e_lfanew);
    auto sec  = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec)
        if (std::strncmp(reinterpret_cast<char const*>(sec->Name), name, 8) == 0)
            return {base + sec->VirtualAddress, base + sec->VirtualAddress + sec->Misc.VirtualSize};
    return {0, 0};
}

static bool inVtable(uintptr_t fn) {
    auto [begin, end] = imageSection(".rdata");
    for (auto p = begin; p + 8 <= end; p += 8)
        if (*reinterpret_cast<uintptr_t const*>(p) == fn) return true;
    return false;
}

static bool loadsString(uint8_t const* body, size_t n, uintptr_t at, std::string_view text) {
    static std::map<std::string_view, uintptr_t> found; // the string's address, searched once
    if (!found.contains(text)) {
        auto [begin, end] = imageSection(".rdata");
        auto hit = std::search(reinterpret_cast<char const*>(begin), reinterpret_cast<char const*>(end), text.begin(), text.end());
        found[text] = hit != reinterpret_cast<char const*>(end) && hit[text.size()] == 0 ? reinterpret_cast<uintptr_t>(hit) : 0;
    }
    if (!found[text]) return false;
    for (size_t p = 0; p + 7 <= n; ++p) // lea r64, [rip+disp32]
        if ((body[p] & 0xFB) == 0x48 && body[p + 1] == 0x8D && (body[p + 2] & 0xC7) == 0x05
            && at + p + 7 + *reinterpret_cast<int32_t const*>(body + p + 3) == found[text])
            return true;
    return false;
}

static bool showsSettings(uint8_t const* body, size_t n, uintptr_t begin) {
    return (n < 0x200 && inVtable(begin)) || loadsString(body, n, begin, "$can_splitscreen");
}

static bool autoAllow(void* ret) {
    enum Kind { Unknown, No, Yes, Gamepad };
    static std::map<void*, Kind> kinds; // callers run often; decide() holds the lock
    auto                         kind = kinds.contains(ret) ? kinds[ret] : Unknown;
    if (kind == Unknown) {
        uintptr_t begin = 0;
        auto      fn    = functionAt(reinterpret_cast<uintptr_t>(ret), begin);
        if (!fn) return false;
        auto body = reinterpret_cast<uint8_t const*>(begin);
        auto size = fn->EndAddress - fn->BeginAddress;
        kind      = begin == gJoinFn || buildsJoinListener(body, size) || showsSettings(body, size, begin) ? Yes
                  : testsGamepadKind(body, size)                                                 ? Gamepad
                                                                                                 : No;
        if (kind == No && !gJoinFn) return false; // may be the join function, which is found in enable()
        kinds[ret] = kind;
    }
    if (kind != Gamepad) return kind == Yes;
    bool yes = true;
    auto path = addPath(ret);
    if (path == AddPath::FreeSlot) yes = false; // let the controller take the slot
    if (path == AddPath::UserPlayer) {
        // The first gamepad belongs to player 1; every later one must get a player of its own.
        static bool firstGiven = false;
        yes = std::exchange(firstGiven, true);
    }
    return yes;
}

static bool decide(char const* name, void* ret, bool original) {
    static std::mutex m;
    std::lock_guard   lock(m);
    auto& c   = gCfg[name];
    auto  rva = reinterpret_cast<uintptr_t>(ret) - gameBase();
    bool  res = autoAllow(ret) || original;
    if (c.seen.insert(rva).second) note("{} called from {:X}: game said {}, returning {}", name, rva, original, res);
    return res;
}

static bool allowSplitScreenDetour(void* self) {
    auto orig = reinterpret_cast<bool (*)(void*)>(gCfg["allowSplitScreen"].origin)(self);
    return decide("allowSplitScreen", _ReturnAddress(), orig);
}

// LeviLamina's getVtableIndex rejects 16-byte member pointers (classes with several bases, like AppPlatform)
// and knows one thunk form, so decode clang's vcall thunk here: mov rax,[rcx] then [rax+disp8/disp32].
static std::optional<uint> thunkSlot(uint8_t const* code) {
    for (int i = 0; i < 4 && code[0] == 0xE9; ++i) code += 5 + *reinterpret_cast<int32_t const*>(code + 1);
    if (code[0] != 0x48 || code[1] != 0x8B || code[2] != 0x01) return std::nullopt;
    auto op = code + 3;
    if (op[0] == 0x48) ++op; // mov rax,[rax+disp] instead of jmp [rax+disp]
    int32_t disp;
    if (op[1] == 0x60 || op[1] == 0x40) disp = static_cast<int8_t>(op[2]);
    else if (op[1] == 0xA0 || op[1] == 0x80) disp = *reinterpret_cast<int32_t const*>(op + 2);
    else if (op[1] == 0x20 || op[1] == 0x00) disp = 0;
    else return std::nullopt;
    if (disp < 0 || disp % 8) return std::nullopt;
    return static_cast<uint>(disp / 8);
}

template <class F>
static ll::memory::FuncPtr* findSlot(void* object, F method, char const* name) {
    struct Raw {
        uint8_t const* code;
        int32_t        adjust; // only present in 16-byte member pointers
    } raw{};
    std::memcpy(&raw, &method, sizeof(method));
    auto index = thunkSlot(raw.code);
    if (!index) {
        note("ERROR: could not find the vtable slot for {} (thunk bytes {:02X})", name, fmt::join(raw.code, raw.code + 16, " "));
        return nullptr;
    }
    auto self = static_cast<char*>(object) + (sizeof(method) > 8 ? raw.adjust : 0);
    return *reinterpret_cast<ll::memory::FuncPtr**>(self) + *index;
}

template <class F>
static ll::memory::FuncPtr* hookSlot(void* object, F method, ll::memory::FuncPtr detour, char const* name, void* originOut = nullptr) {
    auto slot = findSlot(object, method, name);
    if (!slot) return nullptr;
    if (*slot == detour) return slot;
    Hooked h{slot, *slot};
    gCfg[name].origin = h.original; // detours read this, so set it before the slot goes live
    if (originOut) *static_cast<std::atomic<ll::memory::FuncPtr>*>(originOut) = h.original;
    ll::memory::modify(slot, sizeof(*slot), [&] { *slot = detour; });
    gHooks.push_back(h);
    note("Hooked {} (original rva {:X})", name, reinterpret_cast<uintptr_t>(h.original) - gameBase());
    return slot;
}

// Test trigger, so a second player can be added without a second physical controller or cheats:
// write "join <controller>" or "pads" lines into trigger.txt next to the mod; it is run on the client thread and deleted.
static thread_local bool tOurJoin = false; // joins the mod makes itself go through unchanged
static GameControllerHandler_GameCore* controllerHandler();

// Pops the top screen of a scene stack only when it is `name`. The game's schedulePopScreenWithExpectedNames pops
// whatever is on top: it took player 1's toast screen, and with it every toast, the "Join as Player" prompt too.
template <class Stack>
static void popIfTop(Stack const& stack, std::string_view name) {
    if (stack->getScreenName() == name) stack->schedulePopScreen(1);
}

static void dumpPlayers(IMinecraftGame& game);
static void spanMonitors(bool on);
static void accountTest();
static void rejoinAs(SubClientId leaving, int controllerId, int sub, int tries = 0);
static void signInController(SubClientId owner, int controller, int saved, bool wasPlaying = true);
static void* firstPlayerPad();
static void  nameLocalPlayer(int controller, std::string gamertag, int tries);
static std::string callers();
namespace account::own {
int                                 slotsPlaying();
bool                                controllerSignedIn(int controller);
void                                signOutController(int controller);
void                                lendPersonaAuth(std::string const& header);
void                                setDressingOwner(std::string const& pfid);
std::pair<uint64_t, std::string>    savedAccount(int index); // xuid 0 when there is none
} // namespace account::own
static void  freeFirstPad(IMinecraftGame& game, void* pad);
static std::atomic_bool gViewportFromTop = true;

// The world's account id of an Xbox account: a name-based (MD5) UUID of "pocket-auth-1-xuid:<xuid>".
static std::string accountMsaId(uint64_t xuid) {
    auto       text = fmt::format("pocket-auth-1-xuid:{}", xuid);
    uint8_t    h[16]{};
    HCRYPTPROV prov = 0;
    HCRYPTHASH hash = 0;
    DWORD      size = sizeof(h);
    if (CryptAcquireContextW(&prov, nullptr, nullptr, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT)) {
        if (CryptCreateHash(prov, CALG_MD5, 0, 0, &hash)) {
            CryptHashData(hash, reinterpret_cast<BYTE const*>(text.data()), DWORD(text.size()), 0);
            CryptGetHashParam(hash, HP_HASHVAL, h, &size, 0);
            CryptDestroyHash(hash);
        }
        CryptReleaseContext(prov, 0);
    }
    h[6] = (h[6] & 0x0F) | 0x30, h[8] = (h[8] & 0x3F) | 0x80;
    return fmt::format("{:02x}{:02x}{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}", h[0], h[1], h[2],
                       h[3], h[4], h[5], h[6], h[7], h[8], h[9], h[10], h[11], h[12], h[13], h[14], h[15]);
}

static void armWatch();
static void joinAs(IMinecraftGame& game, int controllerId, int sub);
static void openPlayersMenu(int controller, int pad, int who, int tab, int focus, bool focusSquare = false);
static void askToJoin(IMinecraftGame& game, int controller);
static int  padOfController(int controller);
static std::atomic_bool  gLayout3{true}; // "layout3 0": three players in the game's own quarters (see viewportDetour)
static std::atomic<uint32_t> gOthersPx{0}; // players 2-4's largest GuiData pixels (width | height << 16), from the client tick (in a world only)
static std::atomic<void*> gGuiBySub[4]{};    // each player's GuiData, kept by the client thread
static std::atomic<void*> gClientBySub[4]{};
static std::atomic<int>   gNorm3{1};
static void armGuiWatch(uintptr_t addr);
static std::atomic<uintptr_t> gRrObj{0}; // research, see rrDetour
static uintptr_t gGuiWatch = 0;
static std::atomic<int>   gVp3{7};
static std::atomic<bool>  gResize{false}; // research "resize": size every player again now
static std::atomic<int>   gCtxGui{1}; // "ctxgui 0|1" (see frameDetour)
static std::atomic<int>   gFix3{4}; // "fix3 mask": 1 viewport after the game's sizing, 2 screen size data too (see sizeDetour)
static std::atomic<int>   gVpp3{15};
static std::atomic<int>   gVpi3{0};
static std::atomic<int>   gSsd3{0}; // research "ssd3 N" (see pollTrigger)
static bool              gSsdDone = false; // research "vpi3 0|1" (see setViewportDetour) // research "vp3 mask" (see viewportDetour) // research "norm3 N" (see normSizeDetour)
static std::atomic<int>   gDirection{0}; // the split direction of the last three-player layout (0 top and bottom, 1 side by side)
static std::map<int, int> gPlayerMenu; // pad -> the player whose menu it has open (client thread)
// Who has which part of the window, chosen with the menu's screen picker (client thread writes, render thread reads).
// The window is four quarters (bit 0 top left, 1 top right, 2 bottom left, 3 bottom right); each playing player has
// one quarter or a half (two side by side quarters). A quarter nobody has stays black.
static std::atomic<int> gCellsOf[4]{0, 0, 0, 0}; // by player; used when every playing player has a part, without overlaps
static std::atomic<int> gPresent{0};  // a bit per playing player (client thread)
struct Part {
    float x, y, w, h; // parts of the window
};
constexpr int kHalves[4] = {0b0101, 0b1010, 0b0011, 0b1100}; // left, right, top, bottom
static bool   validPart(int cells) { return std::popcount(unsigned(cells)) == 1 || std::find(kHalves, kHalves + 4, cells) != kHalves + 4; }
// the game's own parts: two players halves, three one half and two quarters (side 0 left, 2 top), four in order
static void defaultCells(int present, int side, int (&out)[4]) {
    int players[4], n = 0;
    for (int i = 0; i < 4; ++i) out[i] = 0;
    for (int i = 0; i < 4; ++i)
        if (present >> i & 1) players[n++] = i;
    if (n == 4)
        for (int i = 0; i < 4; ++i) out[i] = 1 << i;
    if (n < 2 || n > 3) return;
    out[players[0]] = kHalves[side];
    int other       = kHalves[side ^ 1];
    if (n == 2) return void(out[players[1]] = other);
    out[players[1]] = other & -other, out[players[2]] = other & ~(other & -other);
}
static int currentSide() { return gDirection == 1 ? 0 : 2; }
// every player's cells: the chosen ones when they fit these players, else the game's own
static void resolveCells(int present, int (&out)[4]) {
    int used = 0;
    bool ok  = true;
    for (int i = 0; i < 4; ++i) {
        out[i] = gCellsOf[i];
        if (!(present >> i & 1)) out[i] = 0;
        else ok = ok && validPart(out[i]) && !(used & out[i]), used |= out[i];
    }
    if (!ok) defaultCells(present, currentSide(), out);
}
static bool customCells(int present) {
    int chosen[4], cells[4];
    for (int i = 0; i < 4; ++i) chosen[i] = (present >> i & 1) ? gCellsOf[i].load() : 0;
    resolveCells(present, cells);
    return std::equal(cells, cells + 4, chosen);
}
static Part partOf(int cells) {
    bool left = cells & 0b0101, right = cells & 0b1010, top = cells & 0b0011, bottom = cells & 0b1100;
    return {left ? 0.f : 0.5f, top ? 0.f : 0.5f, left && right ? 1.f : 0.5f, top && bottom ? 1.f : 0.5f};
}
// `sub`'s part with the chosen arrangement; false when it is not playing or alone
static bool arrangedPart(int sub, Part& out) {
    int present = gPresent, cells[4];
    if (std::popcount(unsigned(present)) < 2 || sub < 0 || sub > 3 || !(present >> sub & 1)) return false;
    resolveCells(present, cells);
    return out = partOf(cells[sub]), true;
}
// A player `who` pushed out of (part of) a half gets a whole half back while one is free: of the same shape if it can
static constexpr void keepHalves(int const (&before)[4], int (&cells)[4], int who) {
    for (int x = 0; x < 4; ++x) {
        if (x == who || std::popcount(unsigned(before[x])) != 2 || std::popcount(unsigned(cells[x])) == 2) continue;
        int others = 0;
        for (int i = 0; i < 4; ++i) others |= i == x ? 0 : cells[i];
        int shape = before[x] == kHalves[0] || before[x] == kHalves[1] ? 0 : 2; // tall halves first, or wide ones
        for (int s : {shape, shape + 1, shape ^ 2, (shape ^ 2) + 1})
            if (!(kHalves[s] & others)) { cells[x] = kHalves[s]; break; }
    }
}
// The picker's moves on `cells` (players' cells). `who` takes quarter `q`: who had it gets one of `who`'s old quarters
// (or, with a half, see keepHalves); the rest of `who`'s old part stays black.
static constexpr void takeQuarter(int (&cells)[4], int who, int q) {
    int before[4]{cells[0], cells[1], cells[2], cells[3]};
    int old = cells[who], bit = 1 << q;
    cells[who] = bit;
    for (int x = 0; x < 4; ++x)
        if (x != who && cells[x] & bit) cells[x] = cells[x] != bit ? cells[x] & ~bit : old & -old;
    keepHalves(before, cells, who);
}
// `who` takes a half: anyone there moves to a free half, else keeps what is left of its part or a free quarter next to it
static constexpr void takeHalf(int (&cells)[4], int who, int half) {
    int before[4]{cells[0], cells[1], cells[2], cells[3]};
    cells[who] = half;
    for (int x = 0; x < 4; ++x) {
        if (x == who || !(cells[x] & half)) continue;
        int was = std::countr_zero(unsigned(cells[x])), rest = cells[x] & ~half;
        if ((cells[x] = rest)) continue;
        int used = 0;
        for (int i = 0; i < 4; ++i) used |= cells[i];
        int pick = -1;
        for (int c : {was ^ 1, was ^ 2, was ^ 3}) // next to it first
            if (!(used >> c & 1)) { pick = c; break; }
        if (pick < 0) // all taken: someone else's half gives up a quarter
            for (int y = 0; y < 4 && pick < 0; ++y)
                if (y != who && std::popcount(unsigned(cells[y])) == 2) pick = std::countr_zero(unsigned(cells[y])), cells[y] &= ~(1 << pick);
        if (pick >= 0) cells[x] = 1 << pick;
    }
    keepHalves(before, cells, who);
}
static_assert([] { // quarters: 1 top left, 2 top right, 4 bottom left, 8 bottom right
    auto is = [](int const (&c)[4], int a, int b, int d) { return c[0] == a && c[1] == b && c[2] == d; };
    int  swap[4]{0b0011, 0b1100}, turn[4]{0b0011, 0b1100}, quarter[4]{0b0011, 0b1100}, three[4]{0b0011, 0b0100, 0b1000};
    takeHalf(swap, 0, 0b1100);   // two players, onto the other's half: they trade halves
    takeHalf(turn, 0, 0b0101);   // to the left half: the other takes the right one
    takeQuarter(quarter, 0, 2);  // to a quarter of the other's half: the other moves to the free half
    takeQuarter(three, 1, 0);    // three players, no half is free: the pushed one keeps its other quarter
    return is(swap, 0b1100, 0b0011, 0) && is(turn, 0b0101, 0b1010, 0) && is(quarter, 0b0100, 0b0011, 0) && is(three, 0b0010, 0b0001, 0b1000);
}());
// A player's part of the window, as parts of the window (x, y, width, height); false when it has none.
template <class Clients>
static bool playerArea(Clients const& clients, int who, float (&area)[4]) {
    float right = 0, bottom = 0;
    for (auto& [sub, c] : clients)
        if (c) {
            auto& v = c->getViewportInfo();
            right = std::max(right, v.offset->x + v.size->x), bottom = std::max(bottom, v.offset->y + v.size->y);
        }
    auto it = clients.find(SubClientId(who));
    if (it == clients.end() || !it->second || right <= 0 || bottom <= 0) return false;
    auto& v = it->second->getViewportInfo();
    area[0] = v.offset->x / right, area[1] = v.offset->y / bottom, area[2] = v.size->x / right, area[3] = v.size->y / bottom;
    return true;
}
static std::map<int, std::chrono::steady_clock::time_point> gJoiningPad; // pad -> when its player was picked (client thread)
static void joinFresh(IMinecraftGame& game, int controller, int sub);
// Experiment (Vibrant Visuals in split screen): which callers of ClientInstance::isSplitScreenActive and the split
// screen counts matter. Every new caller is logged; "vv 0x<rva>" makes that caller see "not split" (vv 0 clears),
// "vvc 0x<rva>" makes it see one screen. 206A115 is the settings lock, on by default.
static std::set<uintptr_t> gVvSites{0x206A115};
static std::set<uintptr_t> gVvCountSites{0x876A50}; // 876A50: on join the game drops the lighting model from VV when count > 1
static std::atomic<int>    gMaxViewId{0};
static std::atomic<int>    gViewNames{0}; // "viewnames": log the next frame's bgfx view ids and names
static std::atomic<int>   gSplitCount{1}; // last split-screen count the game reported
static std::atomic<int>   gVvMaxPlayers{4}; // "vvmax N": up to how many players VV may stay on
// bgfx has 256 views. VV takes ~60 per player screen with reflections, bloom and upscaling off, ~120 with them on, and
// 3 players already lay out 4 screens. So 3+ players keep VV only if 4 screens of the last measurement fit.
static std::atomic<int>   gViewsPerScreen{128}; // highest bgfx view id + 1 over the screens, from the last 5 s with VV kept
static std::atomic<int>   gViewsNoRefl{60};     // the same, measured while reflections were off
static std::atomic<bool>  gVvKept{true};        // the count site's last answer kept VV (else the views measured are non-VV)
// Reflections cost ~60 views per screen, so 3+ players get them turned off in the renderer (the option keeps its value).
// The game pushes each graphics option into a renderer-settings object; reflections go through its vtable slot +0x88.
static ll::memory::FuncPtr gReflSetOrig;
static std::atomic<void*> gReflObj{nullptr};
static std::atomic<int>   gReflWanted{-1};      // the option's value, as the game last pushed it
static std::atomic<bool>  gReflForced{false};   // the renderer has reflections off because of 3+ players
static bool gReflOrig() { return gReflSetOrig && gReflObj; } // reflections can be forced off
static bool vvFits(int n) { // "vvmax 5" or more skips the fit check (testing)
    int perScreen = gReflOrig() ? gViewsNoRefl.load() : gViewsPerScreen.load();
    return n <= gVvMaxPlayers && (n <= 2 || gVvMaxPlayers > 4 || perScreen * 4 <= 256);
}
static bool splitActiveDetour(void* self) {
    auto orig = reinterpret_cast<bool (*)(void*)>(gCfg["isSplitScreenActive"].origin)(self);
    auto rva  = reinterpret_cast<uintptr_t>(_ReturnAddress()) - gameBase();
    static std::mutex m;
    std::lock_guard   lock(m);
    static std::set<std::pair<uintptr_t, bool>> seen;
    if (seen.insert({rva, orig}).second) note("vv: isSplitScreenActive called from {:X}: game said {}", rva, orig);
    // the VV settings stay unlocked up to gVvMaxPlayers
    return gVvSites.contains(rva) && vvFits(gSplitCount) ? false : orig;
}
static void reflSetDetour(void* obj, int value) {
    gReflObj = obj, gReflWanted = value;
    reinterpret_cast<void (*)(void*, int)>(gReflSetOrig)(obj, gReflForced ? 0 : value);
}
// client thread: turns the renderer's reflections off for 3+ players and back to the option's value below that
static void applyReflections(int players) {
    bool force = players >= 3;
    if (!gReflOrig() || gReflWanted < 0 || force == gReflForced) return;
    gReflForced = force;
    note("vv: reflections {} for {} players", force ? "off" : "back on", players);
    reinterpret_cast<void (*)(void*, int)>(gReflSetOrig)(gReflObj, force ? 0 : gReflWanted.load());
}
// 895850 (this = the game) pushes the graphics options into the renderer settings: the client from game+0x18's
// vtable +0x20 (a shared_ptr), its +0x1A40. Hook that object's reflections setter the first time.
static ll::memory::FuncPtr gPushGfxOrig;
static void pushGfxDetour(char* game) {
    if (!gReflSetOrig && game && *reinterpret_cast<void**>(game + 0x260)) {
        std::shared_ptr<char> client;
        auto                  owner = game + 0x18;
        (*reinterpret_cast<void (***)(void*, std::shared_ptr<char>*)>(owner))[0x20 / 8](owner, &client);
        auto settings = client ? *reinterpret_cast<char**>(client.get() + 0x1A40) : nullptr;
        if (settings) {
            auto fn = (*reinterpret_cast<uintptr_t**>(settings))[0x88 / 8];
            note("vv: reflections setter {:X}", fn - gameBase());
            ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(fn), reinterpret_cast<ll::memory::FuncPtr>(&reflSetDetour),
                             &gReflSetOrig, ll::memory::HookPriority::Normal);
        }
    }
    reinterpret_cast<void (*)(char*)>(gPushGfxOrig)(game);
}
// the graphics mode the game uses now (option 703: 0 simple, 1 fancy, 2 VV): the end of the option's override chain
// (Option -> impl at +8 -> override source at +0x238), its value at +0x18, as the game reads it at 895F49
static int graphicsMode() {
    auto client = ll::service::getClientInstance();
    if (!client) return -1;
    auto o = reinterpret_cast<char*>(client->getOptions().get(static_cast<OptionID>(0x2BF)).get());
    for (char* next; (next = *reinterpret_cast<char**>(*reinterpret_cast<char**>(o + 8) + 0x238));) o = next;
    return *reinterpret_cast<int*>(o + 0x18);
}
template <int Which>
static int splitCountDetour(void* self) {
    static constexpr char const* names[] = {"client getSplitScreenCount", "game getSplitScreenCount"};
    int  orig = reinterpret_cast<int (*)(void*)>(gCfg[names[Which]].origin)(self);
    if (Which == 1) orig = uint8_t(orig); // IMinecraftGame's returns one byte
    gSplitCount = orig;
    auto rva  = reinterpret_cast<uintptr_t>(_ReturnAddress()) - gameBase();
    static std::mutex m;
    std::lock_guard   lock(m);
    static std::set<std::pair<uintptr_t, int>> seen;
    if (seen.insert({rva, orig}).second) note("vv: {} called from {:X}: game said {}", names[Which], rva, orig);
    // above gVvMaxPlayers let the game drop VV as usual
    if (!gVvCountSites.contains(rva)) return orig;
    applyReflections(orig);
    // with "one screen" the game turns VV on if it is the preferred mode, so say it only to keep VV that is on now
    int  mode = graphicsMode();
    bool keep = orig > 1 && mode == 2 && vvFits(orig);
    note("vv: {} players, graphics mode {}: {}", orig, mode, keep ? "VV kept" : "the game decides");
    gVvKept   = orig <= 1 || keep;
    return keep ? 1 : orig;
}
// which player views declare their render passes, and with which number (PlayerRenderView::_declarePasses, rva 6BFBBF0)
static ll::memory::FuncPtr gDeclareOrig;
static std::map<std::pair<void*, int>, int> gDeclared;
static std::mutex gDeclaredLock;
static int declarePassesDetour(void* view, void* context, void* declare, int n) {
    { std::lock_guard lock(gDeclaredLock); gDeclared[{view, n}]++; }
    return reinterpret_cast<int (*)(void*, void*, void*, int)>(gDeclareOrig)(view, context, declare, n);
}
// VV research: how often VibrantVisualsFrameRenderer::frameImpl (rva 55F0C90) and BgfxFrameBuilder::endFrame (rva 66226B0) run, from where
using Args8 = uintptr_t;
static ll::memory::FuncPtr gFrameImplOrig, gEndFrameOrig;
static std::map<std::string, int> gVvCalls;
static void vvCount(char const* what, void* ret, Args8 a, Args8 b, Args8 c) {
    std::lock_guard lock(gDeclaredLock);
    gVvCalls[fmt::format("{} from {:X} this {:X} a2 {:X} a3 {:X}", what, uintptr_t(ret) - gameBase(), a, b, c)]++;
}
static thread_local int    gVvPass = -1; // -1: not splitting; 0/1: which view frameImpl renders on this call
static thread_local char** gVvViews = nullptr;
static thread_local char*  gVvViewsBegin = nullptr;
static thread_local char*  gVvViewsEnd   = nullptr;
static std::atomic<int>    gVvTwice{9}; // 9 (default): per-player shadows + view fields; 1-8: earlier experiments, 0: off
static thread_local int    gVvFlags[2];
// research "shskip N": LevelRendererShadowCamera::preRenderUpdate (rva 5359660), one per client; skip the N-th camera seen (1 or 2)
static ll::memory::FuncPtr gShadowCamOrig;
static std::atomic<int>    gShSkip{0};
static void*               gShadowCams[2]{};
static uintptr_t shadowCamDetour(Args8 a, Args8 b, Args8 c, Args8 d, Args8 e, Args8 f, Args8 g, Args8 h) {
    int i = gShadowCams[0] == (void*)a ? 0 : gShadowCams[1] == (void*)a ? 1 : !gShadowCams[0] ? 0 : !gShadowCams[1] ? 1 : 2;
    if (i < 2) gShadowCams[i] = (void*)a;
    { std::lock_guard lock(gDeclaredLock); gVvCalls[fmt::format("shadowcam {} #{}", (void*)a, i)]++; }
    if (gShSkip == i + 1) return 0;
    return reinterpret_cast<uintptr_t (*)(Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8)>(gShadowCamOrig)(a, b, c, d, e, f, g, h);
}
// research: 4E08BB0 (vtable F2149B0 slot 18) is the only caller of the shadow camera update; who calls it, for which object
static ll::memory::FuncPtr gShadowPreOrig;
static uintptr_t shadowPreDetour(Args8 a, Args8 b, Args8 c, Args8 d, Args8 e, Args8 f, Args8 g, Args8 h) {
    { std::lock_guard lock(gDeclaredLock); gVvCalls[fmt::format("shadowpre {:X} client {:X} from {:X}", a, *reinterpret_cast<uintptr_t*>(a + 0x1b8), uintptr_t(_ReturnAddress()) - gameBase())]++; }
    return reinterpret_cast<uintptr_t (*)(Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8)>(gShadowPreOrig)(a, b, c, d, e, f, g, h);
}
// research: BB4B6E0 draws one shadow cascade (called from frameImpl at 55F5AF4); its 7th argument is element i (0x170 bytes) of a
// list frameImpl keeps at [rbp+0x13d0]. Find which frame offset holds that list and log the element as floats
static ll::memory::FuncPtr gCascadeOrig;
static char*               gLastFrame = nullptr;
static thread_local int    gCascListCall = 0; // BB4A800 calls from 55F5A22 in the current frameImpl (one per view)
static std::atomic<int>    gFpSkip{0};        // research "fpskip 1-7": attempts to hide player 1's first-person shadow in player 2's pass (none worked)
static thread_local char*  gFpByte = nullptr;
static thread_local char   gFpOld[3]{};
static thread_local int    gFpLen = 1;
static thread_local Args8  gCascShift    = 0; // in the second pass: skip this many shadow draw entries (view 0's) to reach view 1's
static thread_local char*  gViewsSwapped = nullptr; // views[0] while it holds player 2's +0x370..+0x378 (saved bytes below)
static thread_local char   gViewsSaved[8];
static std::atomic<int>    gFpSwap{1};        // "fpswap 0|1": give player 2's pass its own first-person shadow data
static std::atomic<int>    gCascadeDump{0};
static uintptr_t cascadeDetour(Args8 a, Args8 b, Args8 c, Args8 d, Args8 e, Args8 f, Args8 g, Args8 h, Args8 i, Args8 j, Args8 k, Args8 l) { // 12 arguments (stack up to +0x58)
    auto stack = reinterpret_cast<Args8*>(_AddressOfReturnAddress());
    if (gVvTwice == 9 && gCascListCall >= 2 && gCascShift) g += gCascShift * 0x170; // this player's own shadow draw entry
    // fpskip 4/5/6: in player 2's shadow pass skip one group of object pools (component-mask tests `test eax, imm32` in BB4B6E0),
    // to find the one holding player 1's first-person shadow caster. Setting bit 31 in the mask makes every pool fail the test
    struct Group { uint32_t rva[2], imm[2]; };
    static Group const groups[3] = {{{0xBB4BAA1, 0xBB5B6C1}, {0x100008, 0x100002}},
                                    {{0xBB4EEB1, 0xBB586D1}, {0x80008, 0x80002}},
                                    {{0xBB554D3, 0xBB5A108}, {0x2007008, 0x2007008}}};
    Group const* grp = gVvTwice == 9 && gCascListCall == 2 && gFpSkip >= 4 && gFpSkip <= 6 ? &groups[gFpSkip - 4] : nullptr;
    auto imm = [](Group const* gr, int k) { return reinterpret_cast<uint32_t*>(gameBase() + gr->rva[k]); };
    if (grp) {
        DWORD old;
        for (int k = 0; k < 2; ++k) VirtualProtect(imm(grp, k), 4, PAGE_EXECUTE_READWRITE, &old);
        if (*imm(grp, 0) == grp->imm[0] && *imm(grp, 1) == grp->imm[1]) {
            *imm(grp, 0) |= 0x80000000, *imm(grp, 1) |= 0x80000000;
            std::lock_guard lock(gDeclaredLock);
            gVvCalls[fmt::format("fpskip group {} patched", gFpSkip.load())]++;
        } else grp = nullptr;
    }
    struct Restore { Group const* g; decltype(imm)& f; ~Restore() { if (g) *f(g, 0) = g->imm[0], *f(g, 1) = g->imm[1]; } } restore{grp, imm};
    Args8 idx = f, elem = g; (void)stack; // 6th and 7th arguments (stack slots after the return address and 4 home slots)
    { std::lock_guard lock(gDeclaredLock); gVvCalls[fmt::format("cascade draw #{}", idx)]++; }
    if (gCascadeDump.exchange(0) && idx < 16) {
        Args8 begin = elem - idx * 0x170;
        std::string where;
        if (gLastFrame)
            for (int off = 0; off < 0xF18; off += 8)
                if (*reinterpret_cast<Args8*>(gLastFrame + off) == begin) where += fmt::format(" frame+{:X}", off);
        std::string line = fmt::format("cascade draw #{} list {:X}{}:", idx, begin, where);
        for (int off = 0; off < 0x170; off += 4) line += fmt::format(" {:X}={:g}", off, *reinterpret_cast<float const*>(elem + off));
        note("{}", line);
    }
    return reinterpret_cast<uintptr_t (*)(Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8)>(gCascadeOrig)(a, b, c, d, e, f, g, h, i, j, k, l);
}
// frameImpl's shadow pass copy at rbp+0x27a0 (made by 56670A0 from a 0x170 entry) is destroyed inline (55F62BC): when its
// byte at +0x100 is set, the vector at +0xE8 (begin, end, capacity) is freed with the game's delete (E934B00), big blocks
// through their aligned header. The same here, before making the copy again from another entry.
static void dropPassCopy(char* o) {
    if (!o[0x100]) return;
    char* p = *reinterpret_cast<char**>(o + 0xE8);
    if (p) {
        size_t size = size_t(*reinterpret_cast<char**>(o + 0xF8) - p);
        if (size >= 0x1000) p = *reinterpret_cast<char**>(p - 8), size += 0x27;
        reinterpret_cast<void (*)(void*, size_t)>(gameBase() + 0xE934B00)(p, size);
    }
    std::memset(o + 0xE8, 0, 0x18);
    o[0x100] = 0;
}
// first-person player shadow pass (BB600D0, called at 55F5D5D): BB44450 builds one 0x170 entry per view (from view +0x390)
// into frameImpl's list at rbp+0x13e8, but frameImpl hands every pass the first one, player 1's. In player 2's pass, swap
// in the 2nd entry: 8th arg is frameImpl's copy of it (copy ctor 56674C0, dtor 56676B0), 6th arg = &rbp[0x28d0].
static ll::memory::FuncPtr gFpPassOrig;
static uintptr_t fpPassDetour(Args8 a, Args8 b, Args8 c, Args8 d, Args8 e, Args8 f, Args8 g, Args8 h, Args8 i, Args8 j) {
    auto orig = reinterpret_cast<uintptr_t (*)(Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8)>(gFpPassOrig);
    if (uintptr_t(_ReturnAddress()) - gameBase() != 0x55F5D62) return orig(a, b, c, d, e, f, g, h, i, j);
    char*  rbp   = reinterpret_cast<char*>(f) - 0x28d0;
    char*  beg   = *reinterpret_cast<char**>(rbp + 0x13e8);
    size_t n     = size_t(*reinterpret_cast<char**>(rbp + 0x13f0) - beg) / 0x170;
    { std::lock_guard lock(gDeclaredLock); gVvCalls[fmt::format("fp shadow pass {} entries {}", gCascListCall, n)]++; }
    if (size_t pass = size_t(gCascListCall - 1); gFpSwap && gVvTwice == 9 && pass >= 1 && pass < n) {
        auto copy = reinterpret_cast<void (*)(Args8, char*)>(gameBase() + 0x56674C0);
        auto dtor = reinterpret_cast<void (*)(Args8)>(gameBase() + 0x56676B0);
        dtor(h), copy(h, beg + pass * 0x170);
        // and frameImpl's other copy (rbp+0x27a0, made at 55F5C94 from the first entry), which still centred it on player 1
        if (gFpSwap >= 1) {
            auto copy2 = reinterpret_cast<void (*)(char*, char*)>(gameBase() + 0x56670A0);
            dropPassCopy(rbp + 0x27a0), copy2(rbp + 0x27a0, beg + pass * 0x170);
        }
        *reinterpret_cast<uint16_t*>(rbp + 0x28c8) = std::max<uint16_t>(*reinterpret_cast<uint16_t*>(beg + pass * 0x170 + 0xc), 1);
    }
    return orig(a, b, c, d, e, f, g, h, i, j);
}
// cloud shadow pass (BB640D0, called at 55F60CA): the same as the first-person one, from frameImpl's list at rbp+0x1400 (0x170
// per view; frameImpl itself indexes it by view at 55F9A1D) but handed the first entry, so every player got player 1's cloud
// shadow. In player k's pass: its own entry as the 9th arg, and frameImpl's copy at rbp+0x27a0 (6th arg) made again from it.
static ll::memory::FuncPtr gCloudPassOrig;
static std::atomic<int>    gCloudSwap{1}; // "cloudswap 0|1"
static uintptr_t cloudPassDetour(Args8 a, Args8 b, Args8 c, Args8 d, Args8 e, Args8 f, Args8 g, Args8 h, Args8 i, Args8 j) {
    auto orig = reinterpret_cast<uintptr_t (*)(Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8)>(gCloudPassOrig);
    if (uintptr_t(_ReturnAddress()) - gameBase() != 0x55F60CF) return orig(a, b, c, d, e, f, g, h, i, j);
    char*  rbp = reinterpret_cast<char*>(f) - 0x27a0;
    char*  beg = *reinterpret_cast<char**>(rbp + 0x1400);
    size_t n   = size_t(*reinterpret_cast<char**>(rbp + 0x1408) - beg) / 0x170;
    { std::lock_guard lock(gDeclaredLock); gVvCalls[fmt::format("cloud shadow pass {} entries {}", gCascListCall, n)]++; }
    if (size_t pass = size_t(gCascListCall - 1); gCloudSwap && gVvTwice == 9 && pass >= 1 && pass < n && reinterpret_cast<char*>(i) == beg) {
        char* mine = beg + pass * 0x170;
        auto  copy = reinterpret_cast<void (*)(Args8, char*)>(gameBase() + 0x56670A0);
        dropPassCopy(reinterpret_cast<char*>(f)), copy(f, mine);
        *reinterpret_cast<uint16_t*>(rbp + 0x28c8) = std::max<uint16_t>(*reinterpret_cast<uint16_t*>(mine + 0xc), 1);
        i = Args8(mine);
    }
    return orig(a, b, c, d, e, f, g, h, i, j);
}
// experiment "vvtwice 5": frameImpl builds its shadow cascade list (BB4A800, call at 55F5A22) from views[0]'s cascades only, while
// BB44450 already made a shadow draw entry for every view's cascade. Hand BB4A800 the cascades of all views, back to back.
static ll::memory::FuncPtr gCascListOrig;
static uintptr_t cascListDetour(Args8 a, Args8 b, Args8 c, Args8 d) {
    auto orig = reinterpret_cast<uintptr_t (*)(Args8, Args8, Args8, Args8)>(gCascListOrig);
    if (uintptr_t(_ReturnAddress()) - gameBase() != 0x55F5A27 || !gLastFrame) return orig(a, b, c, d);
    int call = gCascListCall++;
    { std::lock_guard lock(gDeclaredLock); gVvCalls[fmt::format("cascade list built #{} in frameImpl", call)]++; }
    if (gVvTwice == 9) { // per-view shadows: pass k (player k+1's view) builds its cascades from views[k]
        auto   views = reinterpret_cast<char**>(gLastFrame + 0x68);
        size_t bytes = size_t(views[1] - views[0]), n = bytes / 0x618;
        if (call >= 1 && size_t(call) < n && bytes % 0x618 == 0) {
            char* v = views[0] + call * 0x618;
            // frameImpl is a loop over the views, but it also reads views[0] +0x370 (float, at 55F9D93) and +0x374 (RGBA8, at
            // 55F8F1B) directly: give each pass its own view's values, frameImplDetour puts view 0's back
            if (!gViewsSwapped) std::memcpy(gViewsSaved, views[0] + 0x370, 8), gViewsSwapped = views[0];
            std::memcpy(views[0] + 0x370, v + 0x370, 8);
            auto cascades = [](char* view) { return (*reinterpret_cast<char**>(view + 0x380) - *reinterpret_cast<char**>(view + 0x378)) / 0x140; };
            Args8 span[2]{Args8(cascades(v)), *reinterpret_cast<Args8*>(v + 0x378)};
            gCascShift = 0; // BB44450 made the draw entries of all views back to back: skip those of the views before this one
            for (int k = 0; k < call; ++k) gCascShift += int(cascades(views[0] + k * 0x618));
            return orig(a, reinterpret_cast<Args8>(span), c, d);
        }
        return orig(a, b, c, d);
    }
    if (gVvTwice != 5) return orig(a, b, c, d);
    auto views = reinterpret_cast<char**>(gLastFrame + 0x68);
    static thread_local std::vector<char> buf;
    buf.clear();
    for (char* v = views[0]; v && v + 0x618 <= views[1]; v += 0x618)
        buf.insert(buf.end(), *reinterpret_cast<char**>(v + 0x378), *reinterpret_cast<char**>(v + 0x380));
    Args8 span[2]{buf.size() / 0x140, reinterpret_cast<Args8>(buf.data())};
    { std::lock_guard lock(gDeclaredLock); gVvCalls[fmt::format("cascade list from {} entries", span[0])]++; }
    return orig(a, reinterpret_cast<Args8>(span), c, d);
}
// experiment "vvtwice 6": frameImpl sets the shadow cascade view-projection matrices once per frame (567bc30 called at 55F9016, span of
// glm column-major mat4). Shift them by player 2's camera offset: if player 2's shadows land right and player 1's go wrong, both
// views are lit with one shared uniform set (positions are camera-relative)
static float               gCamPos[2][3];
static thread_local int    gMatCall = 0;      // cascade matrix sets in the current frameImpl call (one per view)
static thread_local bool   gMatShifted = false;
static std::atomic<int>    gUniLog{0}; // research "unilog 1": count uniform sets per call site, to find the per-view ones
static ll::memory::FuncPtr gVec4Orig;
static uintptr_t vec4Detour(Args8 a, Args8 b, Args8 c, Args8 d) {
    if (gUniLog) { std::lock_guard lock(gDeclaredLock); gVvCalls[fmt::format("vec4 set from {:X}", uintptr_t(_ReturnAddress()) - gameBase())]++; }
    // fpskip 7: player 1's first-person body shadow comes from its own small shadow map; the lighting reads it through the
    // FirstPersonPlayerShadowsEnabledAndResolution... vec4 (set at 55F9F89). Zero it in player 2's pass (as the game does at 55FB7C0)
    if (gFpSkip == 7 && gVvTwice == 9 && gCascListCall == 2 && uintptr_t(_ReturnAddress()) - gameBase() == 0x55F9F8E && c) {
        auto span = reinterpret_cast<Args8*>(c);
        std::memset(reinterpret_cast<void*>(span[1]), 0, 16 * span[0]);
        std::lock_guard lock(gDeclaredLock);
        gVvCalls["first-person shadow off for player 2"]++;
    }
    return reinterpret_cast<uintptr_t (*)(Args8, Args8, Args8, Args8)>(gVec4Orig)(a, b, c, d);
}
static ll::memory::FuncPtr gMat4Orig;
static uintptr_t mat4Detour(Args8 a, Args8 b, Args8 c, Args8 d) {
    if (gUniLog) { std::lock_guard lock(gDeclaredLock); gVvCalls[fmt::format("mat4 set from {:X}", uintptr_t(_ReturnAddress()) - gameBase())]++; }
    auto ret = uintptr_t(_ReturnAddress()) - gameBase();
    // frameImpl sets the cascade matrices once per view (2 calls per frame); "vvtwice 8" shifts only the second view's
    bool second = false;
    if (ret == 0x55F901B) {
        second = gMatCall++ == 1;
        std::lock_guard lock(gDeclaredLock);
        gVvCalls[fmt::format("cascade matrices set #{} in frameImpl", gMatCall - 1)]++;
    }
    if (gVvTwice == 8 && second && ret == 0x55F901B && c) {
        float d3[3] = {gCamPos[0][0] - gCamPos[1][0], gCamPos[0][1] - gCamPos[1][1], gCamPos[0][2] - gCamPos[1][2]};
        auto  span = reinterpret_cast<Args8*>(c);
        for (Args8 n = 0; n < span[0] && n < 8; ++n) {
            auto m = reinterpret_cast<float*>(span[1]) + n * 16;
            for (int i = 0; i < 4; ++i) m[12 + i] += m[i] * d3[0] + m[4 + i] * d3[1] + m[8 + i] * d3[2];
        }
        gMatShifted = true;
    }
    if (gVvTwice == 8 && ret == 0x55F9064 && gMatShifted && c) { // the inverse matrices: T(-d) * inverse
        gMatShifted = false;
        float d3[3] = {gCamPos[1][0] - gCamPos[0][0], gCamPos[1][1] - gCamPos[0][1], gCamPos[1][2] - gCamPos[0][2]};
        auto  span = reinterpret_cast<Args8*>(c);
        for (Args8 n = 0; n < span[0] && n < 8; ++n) {
            auto m = reinterpret_cast<float*>(span[1]) + n * 16;
            for (int j = 0; j < 4; ++j)
                for (int k = 0; k < 3; ++k) m[4 * j + k] += d3[k] * m[4 * j + 3];
        }
    }
    if ((gVvTwice == 6 || gVvTwice == 7) && ret == 0x55F901B && c) {
        auto  span = reinterpret_cast<Args8*>(c);
        float sign = gVvTwice == 6 ? 1.f : -1.f; // 7: the other direction
        float d3[3] = {sign * (gCamPos[1][0] - gCamPos[0][0]), sign * (gCamPos[1][1] - gCamPos[0][1]), sign * (gCamPos[1][2] - gCamPos[0][2])};
        for (Args8 n = 0; n < span[0] && n < 8; ++n) {
            auto m = reinterpret_cast<float*>(span[1]) + n * 16;
            for (int i = 0; i < 4; ++i) m[12 + i] += m[i] * d3[0] + m[4 + i] * d3[1] + m[8 + i] * d3[2];
        }
        std::lock_guard lock(gDeclaredLock);
        gVvCalls[fmt::format("cascade matrices shifted {} by {:.1f} {:.1f} {:.1f}", span[0], d3[0], d3[1], d3[2])]++;
    }
    return reinterpret_cast<uintptr_t (*)(Args8, Args8, Args8, Args8)>(gMat4Orig)(a, b, c, d);
}
static void frameImplDetour(Args8 a, Args8 b, Args8 c, Args8 d, Args8 e, Args8 f, Args8 g, Args8 h) {
    auto orig = reinterpret_cast<void (*)(Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8)>(gFrameImplOrig);
    gMatCall = 0, gCascListCall = 0, gCascShift = 0;
    if (!gVvTwice || gVvTwice >= 5) {
        orig(a, b, c, d, e, f, g, h);
        if (gFpByte) std::memcpy(gFpByte, gFpOld, gFpLen), gFpByte = nullptr;
        if (gViewsSwapped) std::memcpy(gViewsSwapped + 0x370, gViewsSaved, 8), gViewsSwapped = nullptr;
        return;
    }
    if (gVvTwice == 3) {
        gVvPass = 0, gVvViews = nullptr;
        orig(a, b, c, d, e, f, g, h);
        if (gVvViews) std::swap_ranges(gVvViews[0] + 0x378, gVvViews[0] + 0x390, gVvViews[0] + 0x618 + 0x378);
        gVvPass = -1;
        return;
    }
    for (int pass = 0; pass < 2; ++pass) {
        gVvPass = pass, gVvViews = nullptr;
        orig(a, b, c, d, e, f, g, h);
        if (gVvViews && gVvTwice == 4) {
            char* v = gVvViews[0];
            if (pass == 1) std::swap_ranges(v, v + 0x618, v + 0x618);
            *reinterpret_cast<int*>(v + 0x614) = gVvFlags[0], *reinterpret_cast<int*>(v + 0x618 + 0x614) = gVvFlags[1];
        } else if (gVvViews && gVvTwice == 2) {
            char* v = gVvViews[0];
            *reinterpret_cast<int*>(v + 0x614) = gVvFlags[0], *reinterpret_cast<int*>(v + 0x618 + 0x614) = gVvFlags[1];
            if (pass == 1) std::swap_ranges(v + 0x378, v + 0x390, v + 0x618 + 0x378);
        } else if (gVvViews) gVvViews[0] = gVvViewsBegin, gVvViews[1] = gVvViewsEnd;
        if (!gVvViews) break; // only one view this frame: one call is enough
    }
    gVvPass = -1;
}
// drawScene (rva BB95720): 4th argument points at a gsl::span<PassCamera const>, logged as both words since the order is unsure
static ll::memory::FuncPtr gDrawSceneOrig;
static void drawSceneDetour(Args8 a, Args8 b, Args8 c, Args8 d, Args8 e, Args8 f, Args8 g, Args8 h) {
    auto span = reinterpret_cast<uintptr_t const*>(d);
    {
        std::lock_guard lock(gDeclaredLock);
        gVvCalls[fmt::format("drawScene from {:X} span {:X} {:X}", uintptr_t(_ReturnAddress()) - gameBase(), span[0] < 0x10000 ? span[0] : 0xFFFF,
                             span[1] < 0x10000 ? span[1] : 0xFFFF)]++;
    }
    reinterpret_cast<void (*)(Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8)>(gDrawSceneOrig)(a, b, c, d, e, f, g, h);
}
static std::atomic<int>      gVvSkip{0};
static std::atomic<unsigned> gVvFrame{0};
// BB44450 gets frameImpl's per-frame view list (3rd/2nd arg = &vector of 0x618-byte views); frameImpl renders the first
// view whose +0x614 is 0 (loop at 55F1AF9). "vvskip 3" marks view 0 on odd frames so the second view is picked.
static ll::memory::FuncPtr gViewsOrig;
static std::atomic<int> gFrameDump{0};
static uintptr_t viewsDetour(Args8 a, Args8 b, Args8 c, Args8 d, Args8 e, Args8 f, Args8 g, Args8 h) {
    auto r = reinterpret_cast<uintptr_t (*)(Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8)>(gViewsOrig)(a, b, c, d, e, f, g, h);
    auto vec = reinterpret_cast<char**>(b);
    gLastFrame = reinterpret_cast<char*>(b) - 0x68;
    // the frame time (+0xea0, drives the caustics frame at 560B324) comes from one player's clock or the other's; when one is
    // paused it goes back and forth and the shared caustics state jumps every frame: keep it from going backwards
    if (static float last = 0; vec && vec[1] - vec[0] >= 2 * 0x618) {
        static int back = 0;
        float&     t    = *reinterpret_cast<float*>(gLastFrame + 0xea0);
        if (t >= last || ++back > 120) last = t, back = 0; // 120 backward frames in a row: a real restart (new world)
        else {
            { std::lock_guard lock(gDeclaredLock); gVvCalls["caustics time held"]++; }
            t = last;
        }
    }
    // experiment "vvtwice": frameImpl takes the shadow cascades of views[0] only (view +0x378), so run it once per view:
    // pass 0 sees only the first view, pass 1 only the second; frameImplDetour restores the list afterwards
    if (gVvPass >= 0 && vec && vec[1] - vec[0] == 2 * 0x618) {
        gVvViews = vec, gVvViewsBegin = vec[0], gVvViewsEnd = vec[1];
        if (gVvTwice == 3) std::swap_ranges(vec[0] + 0x378, vec[0] + 0x390, vec[0] + 0x618 + 0x378); // one pass, view 0 gets view 1's cascades
        else if (gVvTwice == 4) { // pass 0: hide view 1; pass 1: swap whole views so player 2 is views[0], hide player 1 (now views[1])
            gVvFlags[0] = *reinterpret_cast<int*>(vec[0] + 0x614), gVvFlags[1] = *reinterpret_cast<int*>(vec[0] + 0x618 + 0x614);
            if (gVvPass == 1) std::swap_ranges(vec[0], vec[0] + 0x618, vec[0] + 0x618);
            *reinterpret_cast<int*>(vec[0] + 0x618 + 0x614) = 1;
        } else if (gVvTwice == 2) { // keep both views, hide the other one with its +0x614 flag; pass 1 swaps the cascade vectors (+0x378, 3 pointers)
            gVvFlags[0] = *reinterpret_cast<int*>(vec[0] + 0x614), gVvFlags[1] = *reinterpret_cast<int*>(vec[0] + 0x618 + 0x614);
            *reinterpret_cast<int*>(vec[0] + (gVvPass == 0 ? 0x618 : 0) + 0x614) = 1;
            if (gVvPass == 1) std::swap_ranges(vec[0] + 0x378, vec[0] + 0x390, vec[0] + 0x618 + 0x378);
        } else if (gVvPass == 0) vec[1] = vec[0] + 0x618;
        else vec[0] += 0x618;
    }
    // research "framedump": log both views (0x618 each) and the first shadow cascade set (frame +0x3A0, 0x148) as hex dwords
    if (vec && vec[0] && vec[1] >= vec[0] && gFrameDump.exchange(0)) {
        auto dump = [](char const* what, char const* p, int size) {
            std::string line = fmt::format("{}:", what);
            for (int off = 0; off < size; off += 4) line += fmt::format(" {:X}={:08X}", off, *reinterpret_cast<uint32_t const*>(p + off));
            note("{}", line);
        };
        for (char* v = vec[0]; v + 0x618 <= vec[1]; v += 0x618) {
            dump("view", v, 0x618);
            { // +0x358: per-view list of uint16 ids (copied into each shadow draw entry by BB44450)
                auto b = *reinterpret_cast<uint16_t**>(v + 0x358), e = *reinterpret_cast<uint16_t**>(v + 0x360);
                std::string ids = fmt::format("view ids ({}):", b && e >= b ? e - b : 0);
                for (auto q = b; q && q < e && q < b + 300; ++q) ids += fmt::format(" {}", *q);
                note("{}", ids);
            }
            // the shadow cascades of this view: vector of 0x140-byte entries at +0x378, logged as floats
            auto cb = *reinterpret_cast<char**>(v + 0x378), ce = *reinterpret_cast<char**>(v + 0x380);
            for (char* c = cb; c && c + 0x140 <= ce && c < cb + 4 * 0x140; c += 0x140) {
                std::string line = fmt::format("cascade {} ptr118 {:X} ptr110 {:X} shadowcams {} {}:", (c - cb) / 0x140, *reinterpret_cast<uintptr_t*>(c + 0x118),
                                               *reinterpret_cast<uintptr_t*>(c + 0x110), gShadowCams[0], gShadowCams[1]);
                for (int off = 0; off < 0x140; off += 4) line += fmt::format(" {:X}={:g}", off, *reinterpret_cast<float const*>(c + off));
                note("{}", line);
                if (auto obj = *reinterpret_cast<uintptr_t const* const*>(c + 0x118); obj && !IsBadReadPtr(obj, 0x400)) {
                    std::string q = "ptr118 qwords:";
                    for (int k = 0; k < 0x80; ++k) q += fmt::format(" {:X}={:X}", k * 8, obj[k]);
                    note("{}", q);
                }
            }
        }
        dump("set0", reinterpret_cast<char const*>(b) - 0x68 + 0x3A0, 0x148);
    }
    if (vec && vec[0] && vec[1] >= vec[0]) {
        size_t      n = size_t(vec[1] - vec[0]) / 0x618;
        std::string flags;
        for (size_t i = 0; i < n && i < 8; ++i) flags += fmt::format(" {}", *reinterpret_cast<int*>(vec[0] + i * 0x618 + 0x614));
        if (gVvSkip == 3 && n >= 2 && (gVvFrame & 1)) *reinterpret_cast<int*>(vec[0] + 0x614) = 1;
        std::lock_guard lock(gDeclaredLock);
        gVvCalls[fmt::format("views {}:{} cascade sets {}", n, flags, *reinterpret_cast<uint64_t const*>(b - 0x68 + 0x8C0))]++; // b = &frame+0x68
    }
    return r;
}
// 66341B0: endFrame builds one 0x618 view per camera the game handed over; 2nd argument is the camera's id byte
static ll::memory::FuncPtr gBuildViewOrig;
static std::atomic<int>    gUiSize{0};
// it has ~20 arguments (16 on the stack): all of them are passed on, or the stack ones arrive as garbage
static uintptr_t buildViewDetour(Args8 a0, Args8 a1, Args8 a2, Args8 a3, Args8 a4, Args8 a5, Args8 a6, Args8 a7, Args8 a8, Args8 a9, Args8 a10, Args8 a11, Args8 a12, Args8 a13, Args8 a14, Args8 a15, Args8 a16, Args8 a17, Args8 a18, Args8 a19, Args8 a20, Args8 a21, Args8 a22, Args8 a23) {
    { std::lock_guard lock(gDeclaredLock); gVvCalls[fmt::format("buildView id {} from {:X}", int(uint8_t(a1)), uintptr_t(_ReturnAddress()) - gameBase())]++; }
    // Each camera's view gets the shared render size (player 1's pixels) and its own rectangle (a3: x, y, w, h). With player 1
    // on a half, the quarters' interface was laid out in that size and squeezed into the top of the quarter: give a camera
    // whose rectangle is smaller than the shared size its own rectangle's size (fix3 bit 131072 turns this off)
    if (!(gFix3 & 131072) && a2 && a3) {
        auto size = reinterpret_cast<uint16_t*>(a2);
        auto rect = reinterpret_cast<float const*>(a3);
        if (rect[2] >= size[0] / 4.f && rect[3] >= size[1] / 4.f && rect[2] <= size[0] && rect[3] <= size[1] && (rect[2] < size[0] || rect[3] < size[1]))
            size[0] = uint16_t(rect[2] + 0.5f), size[1] = uint16_t(rect[3] + 0.5f);
    }
    // research "uisize IWWWWHHHH": give camera I the view size WWWWxHHHH (a2 points at two ushorts, w then h)
    if (int v = gUiSize.load(); v && uint8_t(a1) == v / 100000000) {
        reinterpret_cast<uint16_t*>(a2)[0] = uint16_t(v / 10000 % 10000);
        reinterpret_cast<uint16_t*>(a2)[1] = uint16_t(v % 10000);
    }
    return reinterpret_cast<uintptr_t (*)(Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8)>(gBuildViewOrig)(a0, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12, a13, a14, a15, a16, a17, a18, a19, a20, a21, a22, a23);
}
// bgfx's frame (BC661E0) fails fast with "Disabling dynamic texture handles is not supported" when the reset flags drop
// 0x400000, which VV turned on. The game drops VV when a 3rd player joins (or from the settings), so that crashed. Keep the
// flag on instead: the fatal call at BC666CB becomes "or dword [rsi+0x1ebf19c], 0x400000; jmp BC666FF".
static void patchBgfxDynamicTextures() {
    auto at = reinterpret_cast<uint8_t*>(gameBase() + 0xBC666CB);
    static uint8_t const orig[17] = {0x48, 0x8D, 0x15, 0xE5, 0x49, 0xBA, 0x03, 0xB9, 0x02, 0x00, 0x00, 0x00, 0xE8, 0x34, 0x7E, 0xFF, 0xFF};
    static uint8_t const keep[17] = {0x81, 0x8E, 0x9C, 0xF1, 0xEB, 0x01, 0x00, 0x00, 0x40, 0x00, 0xEB, 0x28, 0x90, 0x90, 0x90, 0x90, 0x90};
    if (std::memcmp(at, orig, 17)) return note("bgfx: unexpected bytes at BC666CB, not patched");
    DWORD old;
    VirtualProtect(at, 17, PAGE_EXECUTE_READWRITE, &old);
    std::memcpy(at, keep, 17);
    VirtualProtect(at, 17, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, 17);
}
// bgfx's init (BC62A90) picks single-threaded mode only when it runs on the thread that called bgfx::renderFrame first.
// With VV on, a 3rd player makes the game re-init bgfx from another thread: bgfx then waits for a render thread that the game
// never runs (frame() blocks in renderSemWait, BC64EAE) and everything freezes. This game always renders inside frame(), so
// keep it single-threaded: "sete dil" at BC62B03 becomes "mov dil, 1".
static void patchBgfxSingleThreaded() {
    auto at = reinterpret_cast<uint8_t*>(gameBase() + 0xBC62B03);
    static uint8_t const orig[4] = {0x40, 0x0F, 0x94, 0xC7}, keep[4] = {0x40, 0xB7, 0x01, 0x90};
    if (std::memcmp(at, orig, 4)) return note("bgfx: unexpected bytes at BC62B03, not patched");
    DWORD old;
    VirtualProtect(at, 4, PAGE_EXECUTE_READWRITE, &old);
    std::memcpy(at, keep, 4);
    VirtualProtect(at, 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, 4);
}
// research: who (re)initialises bgfx, from which thread
static ll::memory::FuncPtr gBgfxInitOrig;
static uintptr_t bgfxInitDetour(Args8 a, Args8 b, Args8 c, Args8 d, Args8 e, Args8 f, Args8 g, Args8 h) {
    void*       frames[16];
    USHORT      n = RtlCaptureStackBackTrace(0, 16, frames, nullptr);
    std::string where;
    for (USHORT i = 0; i < n; ++i)
        if (auto x = uintptr_t(frames[i]); x >= gameBase() && x < gameBase() + 0x13847000) where += fmt::format(" {:X}", x - gameBase());
    note("bgfx init on thread {} from{}", GetCurrentThreadId(), where);
    return reinterpret_cast<uintptr_t (*)(Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8)>(gBgfxInitOrig)(a, b, c, d, e, f, g, h);
}
// The per-client camera callback (944000) skips non-primary clients when deferred (VV) is on, jne at 9441BA: NOP it so every player gets VV
static void patchVvAll(bool on) {
    auto at = reinterpret_cast<uint8_t*>(gameBase() + 0x9441BA);
    static uint8_t const orig[6] = {0x0F, 0x85, 0xD5, 0x19, 0x00, 0x00}, nops[6] = {0x66, 0x0F, 0x1F, 0x44, 0x00, 0x00};
    if (std::memcmp(at, orig, 6) && std::memcmp(at, nops, 6)) return note("vvall: unexpected bytes, not patched");
    DWORD old;
    VirtualProtect(at, 6, PAGE_EXECUTE_READWRITE, &old);
    std::memcpy(at, on ? nops : orig, 6);
    VirtualProtect(at, 6, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, 6);
    note("vvall: {}", on);
}
static std::atomic<int> gVvFirst{0}, gCamDump{0}, gVvOrigin{0}; // vvfirst 2: alternate the first camera every frame
static std::atomic<unsigned> gVvFrameSwap{0};
// experiment "vvorigin 1|2": VV computes shadows around the first camera's position (entry +0x124) and every view is drawn relative
// to its own position, so player 2 gets the shadows shifted. Move camera 2's origin onto camera 1's and put the difference into its
// view matrices (+0x24 and +0xA4, 4x4 floats); 1 = column-major (translation at +0x30 of the matrix), 2 = row-major (at +0xC/+0x1C/+0x2C)
static void shareCameraOrigin(uintptr_t cam0, uintptr_t cam1, int layout) {
    auto f  = [](uintptr_t p, int off) -> float& { return *reinterpret_cast<float*>(p + off); };
    float d[3] = {f(cam1, 0x124) - f(cam0, 0x124), f(cam1, 0x128) - f(cam0, 0x128), f(cam1, 0x12C) - f(cam0, 0x12C)};
    for (int m : {0x24, 0xA4}) {
        auto at = [&](int row, int col) -> float& { return f(cam1, m + 4 * (layout == 1 ? col * 4 + row : row * 4 + col)); };
        for (int row = 0; row < 3; ++row) at(row, 3) = -(at(row, 0) * d[0] + at(row, 1) * d[1] + at(row, 2) * d[2]);
    }
    for (int off : {0x124, 0x128, 0x12C}) f(cam1, off) = f(cam0, off);
}
static void endFrameDetour(Args8 a, Args8 b, Args8 c, Args8 d) {
    // The shared render size (the game: player 1's pixels) becomes the largest part's, so a player moved by the screen
    // picker to a bigger part than player 1's is not cut to player 1's size (smaller parts: see buildViewDetour)
    if (!(gFix3 & 262144) && a && a == *reinterpret_cast<uintptr_t const*>(gameBase() + 0x128C3048)) {
        uint32_t others = gOthersPx; // never larger than player 1 alone; not their GuiData: it is freed on the client thread when they leave
        uint16_t w = uint16_t(others), h = uint16_t(others >> 16);
        if (auto gui = gGuiBySub[0].load()) {
            auto px = reinterpret_cast<float const*>(uintptr_t(gui) + 0x48);
            w = std::max(w, uint16_t(px[0])), h = std::max(h, uint16_t(px[1]));
        }
        auto size = reinterpret_cast<uint16_t*>(a + 0x6EA); // window width, height, then render width, height
        if (w && h) size[2] = std::min(w, size[0]), size[3] = std::min(h, size[1]);
    }
    if (auto ctx = reinterpret_cast<uintptr_t const*>(b); ctx && ctx[0x40 / 8] - ctx[0x38 / 8] == 2 * 0x208)
        for (int i = 0; i < 2; ++i)
            for (int k = 0; k < 3; ++k) gCamPos[i][k] = *reinterpret_cast<float const*>(ctx[0x38 / 8] + i * 0x208 + 0x124 + 4 * k);
    if (auto ctx = reinterpret_cast<uintptr_t const*>(b); ctx && gVvOrigin && ctx[0x40 / 8] - ctx[0x38 / 8] == 2 * 0x208)
        shareCameraOrigin(ctx[0x38 / 8], ctx[0x38 / 8] + 0x208, gVvOrigin);
    // research "camdump": log every camera entry (0x208 bytes) as floats, to find the per-camera world origin
    if (auto ctx = reinterpret_cast<uintptr_t const*>(b); ctx && gCamDump.exchange(0)) {
        for (auto cam = ctx[0x38 / 8]; cam + 0x208 <= ctx[0x40 / 8]; cam += 0x208) {
            std::string line = fmt::format("cam id {}:", *reinterpret_cast<uint8_t const*>(cam));
            for (int off = 4; off + 4 <= 0x208; off += 4) {
                float v = *reinterpret_cast<float const*>(cam + off);
                line += fmt::format(" {:X}={:.6g}", off, v);
            }
            note("{}", line);
        }
    }
    // experiment "vvfirst 1": put player 2's camera first, to test if VV's shadows/lighting follow the first camera
    if (auto ctx = reinterpret_cast<uintptr_t const*>(b); ctx && gVvFirst && ctx[0x40 / 8] - ctx[0x38 / 8] == 2 * 0x208 && (gVvFirst == 1 || (++gVvFrameSwap & 1)))
        std::swap_ranges(reinterpret_cast<char*>(ctx[0x38 / 8]), reinterpret_cast<char*>(ctx[0x38 / 8]) + 0x208, reinterpret_cast<char*>(ctx[0x38 / 8]) + 0x208);
    if (auto ctx = reinterpret_cast<uintptr_t const*>(b)) {
        std::lock_guard lock(gDeclaredLock);
        // endFrame loops over two camera lists (stride 0x208, id byte first): +0x38..+0x40 then the VV one +0x50..+0x58
        for (int off : {0x38, 0x50}) {
            auto beg = ctx[off / 8], end = ctx[off / 8 + 1];
            std::string ids;
            if (end < beg || (end - beg) % 0x208 || end - beg > 16 * 0x208) ids = "bad";
            else for (auto c = beg; c < end; c += 0x208) ids += fmt::format(" {}", *reinterpret_cast<uint8_t const*>(c));
            gVvCalls[fmt::format("cams+{:X}:{}", off, ids)]++;
        }
    }
    vvCount("endFrame", _ReturnAddress(), a, 0, 0);
    reinterpret_cast<void (*)(Args8, Args8, Args8, Args8)>(gEndFrameOrig)(a, b, c, d);
}
// VV research: which level renderers / cameras the game draws each frame, per client
// experiment "vvskip": 1 skips the first-seen client's LevelRendererCamera::render on odd frames, 2 its renderLevel
static void*                 gFirstLevel  = nullptr;
static void*                 gFirstCamera = nullptr;
// VV research: who changes int options (graphics mode: 1 Fancy, 2 Vibrant Visuals) when player 2 joins
static std::atomic<IntOption*> gGfxOption{nullptr}; // the graphics mode option (seen set by the settings screen or a join)
LL_AUTO_TYPE_INSTANCE_HOOK(VvOptionHook, ll::memory::HookPriority::Normal, IntOption, &IntOption::set, void, int value, bool save) {
    auto from = uintptr_t(_ReturnAddress()) - gameBase();
    note("option set {:X} to {} save {} from {:X}", reinterpret_cast<uintptr_t>(this), value, save, from);
    if (from == 0xB61CC9 || from == 0x876BA0) gGfxOption = this;
    origin(value, save);
}
// research: where JSON UI screens get the mouse pointer (screen pixels?) and their size; a line per call while
// "ptrlog N" counts down
static std::atomic<int> gPtrLog{400}; // on from the start: the next real mouse use gets logged
static std::atomic<int> gCohFix{1}; // "cohfix 0": Ore UI gets the window's mouse position, 1: minus player 1's part offset (see cohMouseDetour)
// research: UIScene::handlePointerLocation (4CCE060): the event's x, y (shorts at +4, +6) before the scene maps them with
// its player's viewport offset and GUI scale
static ll::memory::FuncPtr gScenePtrOrig = nullptr;
static uintptr_t scenePtrDetour(Args8 scene, Args8 event, Args8 focus, Args8 d) {
    if (gPtrLog > 0 && gPtrLog-- > 0 && event)
        note("ptrlog: scene {:X} from {:X} event {} {}", uintptr_t(scene), uintptr_t(_ReturnAddress()) - gameBase(),
             reinterpret_cast<short const*>(event)[2], reinterpret_cast<short const*>(event)[3]);
    return reinterpret_cast<uintptr_t (*)(Args8, Args8, Args8, Args8)>(gScenePtrOrig)(scene, event, focus, d);
}
LL_AUTO_TYPE_INSTANCE_HOOK(PointerHook, ll::memory::HookPriority::Normal, ScreenView, &ScreenView::_handlePointerLocation, void,
                           glm::vec2 const& position, FocusImpact focus, bool motionless, bool scrolling) {
    if (gPtrLog > 0 && gPtrLog-- > 0)
        note("ptrlog: {} at {} {} size {} {} from {:X}", getScreenName(), position.x, position.y, this->mSize->x, this->mSize->y,
             uintptr_t(_ReturnAddress()) - gameBase());
    origin(position, focus, motionless, scrolling);
}
LL_AUTO_TYPE_INSTANCE_HOOK(VvLevelHook, ll::memory::HookPriority::Normal, LevelRenderer, &LevelRenderer::renderLevel, void, ScreenContext& sc, FrameRenderObject const& ro) {
    { std::lock_guard lock(gDeclaredLock); gVvCalls[fmt::format("renderLevel {}", (void*)this)]++; }
    if (!gFirstLevel) gFirstLevel = this;
    if (gVvSkip == 2 && this == gFirstLevel && (gVvFrame & 1)) return;
    origin(sc, ro);
}
LL_AUTO_TYPE_INSTANCE_HOOK(VvCameraHook, ll::memory::HookPriority::Normal, LevelRendererCamera, &LevelRendererCamera::$render, void, BaseActorRenderContext& c, ViewRenderObject const& ro, IClientInstance& ci) {
    { std::lock_guard lock(gDeclaredLock); gVvCalls[fmt::format("camera.render {} type {} client {}", (void*)this, int(this->getCameraType()), (void*)&ci)]++; }
    if (!gFirstCamera) gFirstCamera = this;
    if (gVvSkip == 1 && this == gFirstCamera && (gVvFrame & 1)) return;
    origin(c, ro, ci);
}
// research (three players): each player's interface size, from the whole screen, the safe zone and its part of the
// screen; "guiscale3 N" makes it N for everyone while three play (0: the game's own)
static std::atomic<int> gGuiScale3{0};
// Settings > Interface size, each player's own, [0] for the HUD and [1] for menus: that many steps bigger than the
// game's while several play, never bigger than one player's with the whole window ("uiSize1".."uiSize4" and
// "menuSize1".."menuSize4" in config.json). The game has one size per player: it changes as a menu opens or closes.
constexpr int            kUiBiggest = 4;
constexpr char const*    kUiSizeKey[2]{"uiSize", "menuSize"};
static std::atomic<int>  gUiBigger[2][4]{};
static std::atomic<bool> gUiInMenu[4]{}; // the player's top screen is not the HUD (pollTrigger)
static float            gWholeGuiScale = 0; // the game's interface size with the whole window (pollTrigger)
static Vec2             gLastScreen{}, gLastSafe{};
static int              gNudgeWindow = 0; // steps left of the window size nudge (client thread) // the whole screen and safe zone the game last sized an interface for
LL_AUTO_TYPE_INSTANCE_HOOK(GuiScaleHook, ll::memory::HookPriority::Normal, GuiData, &GuiData::calculateGuiScale, float, Vec2 const& screen,
                           Vec2 const& safe, ::cg::math::Rect<float> const& part) {
    float r = origin(screen, safe, part);
    gLastScreen = screen, gLastSafe = safe;
    auto  f = reinterpret_cast<float const*>(&part); // x, y, width, height
    // three players: players 2 and 3 get the size of player 1's half too. Every player's interface must have one size
    // (seen with screenshots: mixed sizes drew the HUD of some at half their part, or not at all), and the half's is
    // the one the game would use for two players.
    if (gSplitCount == 3 && gLayout3 && f[2] <= 0.5f && f[3] <= 0.5f) {
        auto half = part;
        reinterpret_cast<float*>(&half)[gDirection == 1 ? 3 : 2] = 1;
        r = origin(screen, safe, half);
    }
    if (int forced = gGuiScale3; forced > 0 && gSplitCount == 3 && gLayout3) return float(forced);
    int more = 0;
    for (int i = 0; i < 4; ++i)
        if (gGuiBySub[i].load() == this) more = gUiBigger[gUiInMenu[i]][i];
    if (more > 0 && (f[2] < 1 || f[3] < 1)) {
        // the game's own sizing with the whole window as the part still gives a quarter's size (it uses this GuiData's)
        r += float(more);
        if (gWholeGuiScale > 0) r = std::min(r, gWholeGuiScale);
    }
    {
        static std::set<std::string> seen;
        static std::mutex            m;
        auto line = fmt::format("gui scale: screen {}x{} safe {}x{} part {} {} {} {} -> {} (bigger {})", screen.x, screen.y, safe.x, safe.y, f[0], f[1], f[2], f[3], r, more);
        std::lock_guard lock(m);
        if (seen.insert(line).second) note("{}", line);
    }
    return r;
}
// One player's interface is sized again at once: the game's own per-player sizing (65AAA00), then every open screen is
// laid out for the new size (client thread)
static void resizeInterface(IClientInstance& c) {
    if (gLastScreen.x <= 0) return;
    reinterpret_cast<void (*)(void*, Vec2 const*, Vec2 const*)>(gameBase() + 0x65AAA00)(&c, &gLastScreen, &gLastSafe);
    auto gui = c.getGuiData().get();
    if (!gui) return;
    auto layOut = [&](ISceneStack* stack) {
        if (!stack) return;
        for (auto& el : *static_cast<SceneStack*>(stack)->mScreenStack)
            if (auto scene = static_cast<std::shared_ptr<AbstractScene>&>(el.mScene)) scene->setSize(gui->mScreenSizeData);
    };
    layOut(c.getClientSceneStack().get());
    if (c.getClientSubId() == SubClientId::PrimaryClient) layOut(&c.getMainSceneStackInterface());
}
// how often each GameRenderer draws a frame, logged every 5 seconds (a frozen player's renderer stops, or not)
static std::map<void*, int> gRenderCalls;
static std::atomic<int> gVvSwap{0}; // experiment: "vvswap 1" swaps the first two player views every other frame
LL_AUTO_TYPE_INSTANCE_HOOK(VvRenderHook, ll::memory::HookPriority::Normal, GameRenderer, &GameRenderer::renderCurrentFrame, void, float a) {
    static unsigned frame = 0;
    static bool     f6Was = false; // experiment: F6 in the game turns the primary-client swap on and off
    ++gVvFrame;
    bool            f6    = GetAsyncKeyState(VK_F6) & 0x8000;
    if (f6 && !f6Was) note("vvswap: {} (F6)", gVvSwap = gVvSwap ? 0 : 2);
    f6Was = f6;
    auto& views = *this->mPlayerViews;
    bool  swap  = gVvSwap && views.size() >= 2 && (++frame & 1);
    if (gVvSwap == 2) swap = false;
    // "vvswap 2": every other frame the renderer's own client and primary client point at player 2 instead
    IClientInstance** ptrs[2] = {reinterpret_cast<IClientInstance**>(reinterpret_cast<char*>(&this->mClient) + 16),
                                 reinterpret_cast<IClientInstance**>(reinterpret_cast<char*>(&this->mPrimaryClient) + 16)};
    IClientInstance*  saved[2] = {*ptrs[0], *ptrs[1]};
    bool              moved    = false;
    if (gVvSwap == 2 && (frame & 1)) {
        if (auto client = ll::service::getClientInstance())
            for (auto& [sub, other] : client->getMinecraftGame().getClientInstanceMap())
                if (int(sub) == 1 && other) *ptrs[0] = *ptrs[1] = &*other, moved = true;
    }
    if (gVvSwap == 1 && swap) std::swap(views[0], views[1]);
    origin(a);
    if (gVvSwap == 1 && swap) std::swap(views[0], views[1]);
    if (moved) *ptrs[0] = saved[0], *ptrs[1] = saved[1];
    static auto last = std::chrono::steady_clock::now();
    gRenderCalls[this]++;
    if (auto now = std::chrono::steady_clock::now(); now - last > std::chrono::seconds(5)) {
        last = now;
        std::string line;
        for (auto& [r, n] : gRenderCalls) line += fmt::format(" {}:{}", r, n);
        std::lock_guard lock(gDeclaredLock);
        for (auto& [k, c] : gDeclared) line += fmt::format(" | view {} #{}: {}", k.first, k.second, c);
        for (auto& [k, c] : gVvCalls) line += fmt::format(" | {}: {}", k, c);
        gVvCalls.clear();
        int maxView = gMaxViewId.exchange(0), n = gSplitCount;
        if (maxView && gVvKept && (gReflForced || gReflWanted == 0))
            gViewsNoRefl = (maxView + 1) / (n >= 3 ? 4 : std::max(n, 1));
        if (maxView && gVvKept) gViewsPerScreen = (maxView + 1) / (n >= 3 ? 4 : std::max(n, 1));
        note("vv: frames per renderer in 5 s (max bgfx view {}, {} per screen, {} without reflections):{}", maxView,
             gViewsPerScreen.load(), gViewsNoRefl.load(), line);
        gRenderCalls.clear();
        gDeclared.clear();
    }
}

// research "vplog 1|0": every distinct D3D12 viewport / scissor rect the game sets, counted while on, logged when turned off.
// The command-list functions are found through a throwaway device of our own (same d3d12 code as the game's)
static ll::memory::FuncPtr          gRsVpOrig = nullptr, gRsScOrig = nullptr;
static std::atomic<int>             gVpLog{0};
static std::mutex                   gVpMu;
static std::map<std::string, int>   gVpSeen;
static void rsVpDetour(void* self, unsigned n, float const* v) { // D3D12_VIEWPORT: x, y, w, h, min, max
    if (gVpLog && n) { std::lock_guard l(gVpMu); gVpSeen[fmt::format("vp {} {} {} {} x{}", v[0], v[1], v[2], v[3], n)]++; }
    reinterpret_cast<void (*)(void*, unsigned, float const*)>(gRsVpOrig)(self, n, v);
}
static void rsScDetour(void* self, unsigned n, long const* r) { // RECT: left, top, right, bottom
    if (gVpLog && n) { std::lock_guard l(gVpMu); gVpSeen[fmt::format("sc {} {} {} {} x{}", r[0], r[1], r[2], r[3], n)]++; }
    reinterpret_cast<void (*)(void*, unsigned, long const*)>(gRsScOrig)(self, n, r);
}
static void hookViewports() {
    if (gRsVpOrig) return;
    auto d3d = LoadLibraryW(L"d3d12.dll");
    using Create = HRESULT(WINAPI*)(IUnknown*, int, REFIID, void**);
    auto create = d3d ? reinterpret_cast<Create>(GetProcAddress(d3d, "D3D12CreateDevice")) : nullptr;
    static GUID const devId   = {0x189819f1, 0x1db6, 0x4b57, {0xbe, 0x54, 0x18, 0x21, 0x33, 0x9b, 0x85, 0xf7}}; // ID3D12Device
    static GUID const allocId = {0x6102dee4, 0xaf59, 0x4b09, {0xb9, 0x99, 0xb4, 0x4d, 0x73, 0xf0, 0x9b, 0x24}}; // ID3D12CommandAllocator
    static GUID const listId  = {0x5b160d0f, 0xac1b, 0x4185, {0x8b, 0xa8, 0xb3, 0xae, 0x42, 0xa5, 0xa4, 0x55}}; // ID3D12GraphicsCommandList
    void *dev = nullptr, *alloc = nullptr, *list = nullptr;
    if (!create || create(nullptr, 0xb000, devId, &dev) < 0) return note("vplog: no device");
    auto vt = *reinterpret_cast<void***>(dev);
    // ID3D12Device: 9 CreateCommandAllocator(type, riid, out), 12 CreateCommandList(mask, type, alloc, pso, riid, out)
    reinterpret_cast<HRESULT (*)(void*, int, REFIID, void**)>(vt[9])(dev, 0, allocId, &alloc);
    if (alloc) reinterpret_cast<HRESULT (*)(void*, unsigned, int, void*, void*, REFIID, void**)>(vt[12])(dev, 0, 0, alloc, nullptr, listId, &list);
    if (!list) return note("vplog: no command list");
    auto lv = *reinterpret_cast<void***>(list);
    ll::memory::hook(lv[21], reinterpret_cast<ll::memory::FuncPtr>(&rsVpDetour), &gRsVpOrig, ll::memory::HookPriority::Normal);
    ll::memory::hook(lv[22], reinterpret_cast<ll::memory::FuncPtr>(&rsScDetour), &gRsScOrig, ll::memory::HookPriority::Normal);
    note("vplog: hooked {} {}", lv[21], lv[22]); // the throwaway objects are kept (released, the code could unload)
}
static void runTrigger(std::string const& cmd, int arg) {
    auto client = ll::service::getClientInstance();
    if (!client) return note("trigger {}: no client instance", cmd);
    auto& game = client->getMinecraftGame();
    if (cmd == "pads") dumpPlayers(game); // the same as F9
    if (cmd == "shot") overlay::screenshot((MyMod::getInstance().getSelf().getModDir() / "shot.png").wstring()); // research
    if (cmd == "menu") { // research: the mod's menu for controller `arg` (-1: player 1's), moved by nobody (see "press")
        int controller = arg >= 0 ? arg : 0;
        int who        = -1;
        for (auto& [sub, c] : game.getClientInstanceMap())
            if (c && c->getControllerId() == controller) who = int(sub);
        openPlayersMenu(controller, -2, who, 0, -1);
    }
    if (cmd == "press") overlay::press(-2, uint16_t(arg)); // research: buttons for the menu "menu" opened
    if (cmd == "close") overlay::close();
    if (cmd == "popmain") { // research: closes the top screen of the shared layer
        auto stack = client->getMainSceneStack().get().get();
        note("trigger popmain: closing {}", stack->getScreenName());
        stack->schedulePopScreen(1);
    }
    if (cmd == "account2") accountTest(); // test: a second Xbox account for the free controller
    if (cmd == "span") spanMonitors(arg != 0);      // test: the game window over two screens
    if (cmd == "spany") gViewportFromTop = arg != 0; // test: which corner the viewports count from
    if (cmd == "free") { // test: player 1's controller gets a slot of its own (the pause menu's red button)
        if (auto pad = firstPlayerPad()) return freeFirstPad(game, pad);
        return note("trigger free: player 1 has no controller");
    }
    if (cmd == "forget") { // repair: the open world forgets saved account `arg`'s link to a character (it starts anew)
        auto [xuid, gamertag] = account::own::savedAccount(arg);
        if (!xuid) return note("trigger forget: no saved account {}", arg);
        auto level = ll::service::getLevel();
        if (!level) return note("trigger forget: no world is open");
        auto key = "player_" + accountMsaId(xuid);
        (void)level->getLevelStorage().deleteData(key, DBHelpers::Category::Player);
        return note("trigger forget: {} ({}) is no longer linked to a character in this world", gamertag, key);
    }
    if (cmd == "login") { // test: the player on controller `arg` signs in with the window, as "Login with Xbox"
        for (auto& [sub, other] : game.getClientInstanceMap())
            if (other && other->getControllerId() == arg && sub != SubClientId::PrimaryClient) return signInController(sub, arg, -1);
        return note("trigger login: no split-screen player on controller {}", arg);
    }
    if (cmd == "slot") { // test: the player on controller `arg` becomes the first saved split-screen account
        for (auto& [sub, other] : game.getClientInstanceMap())
            if (other && other->getControllerId() == arg && sub != SubClientId::PrimaryClient) {
                int saved = account::own::slotsPlaying(); // the next saved account not playing yet
                note("trigger slot: player {} on controller {} signs in as saved account {}", int(sub) + 1, arg, saved);
                return signInController(sub, arg, saved);
            }
        return note("trigger slot: no split-screen player on controller {}", arg);
    }
    if (cmd == "camdump") gCamDump = 1;
    if (cmd == "uisize") note("uisize: {}", gUiSize = arg);
    if (cmd == "splitdir") client->getOptions().setSplitscreenDirection(arg); // test: 1 side by side, 0 top and bottom
    if (cmd == "vplog") {
        hookViewports();
        gVpLog = arg;
        if (!arg) {
            std::lock_guard l(gVpMu);
            for (auto& [k, c] : gVpSeen) note("vplog: {} : {}", k, c);
            gVpSeen.clear();
        }
    }
    if (cmd == "framedump") gFrameDump = 1;
    if (cmd == "shskip") note("shskip: {}", gShSkip = arg);
    if (cmd == "cascdump") gCascadeDump = 1;
    if (cmd == "unilog") note("unilog: {}", gUniLog = arg);
    if (cmd == "watchst") armWatch();
    if (cmd == "viewnames") gViewNames = 2;
    if (cmd == "joinas") joinAs(game, arg, arg); // test: controller `arg` joins as split-screen player `arg` without the menu
    if (cmd == "ptrlog") gPtrLog = arg;
    if (cmd == "cohfix") note("cohfix: {}", gCohFix = arg);
    if (cmd == "ptroff") note("ptroff: OreUI::Scene pointer x at +{:X}, ScreenView size at +{:X}", offsetof(OreUI::Scene, mCurrentPointerPositionX), offsetof(ScreenView, mSize));
    if (cmd == "ptr") // research: each player's viewport (the mouse is mapped with its offset, see 4CCE060) and its part
        for (auto& [id, c] : game.getClientInstanceMap())
            if (c) {
                auto& info = c->getViewportInfo();
                Part  p{};
                bool  has = arrangedPart(int(id), p);
                note("ptr: p{} viewport size {} {} offset {} {}; part {} {} {} {} ({})", int(id) + 1, info.size->x, info.size->y,
                     info.offset->x, info.offset->y, p.x, p.y, p.w, p.h, has);
            }
    if (cmd == "ptr") { // research: each player's Ore UI scenes and where they think the mouse pointer is
        auto logStack = [](char const* what, int sub, ISceneStack* is) {
            auto stack = static_cast<SceneStack*>(is);
            for (auto& el : *stack->mScreenStack) {
                AbstractScene* scene = static_cast<std::shared_ptr<AbstractScene>&>(el.mScene).get();
                if (!scene) continue;
                auto name = scene->getScreenName();
                if (auto route = scene->getRoute(); !route.empty()) {
                    auto s = static_cast<OreUI::Scene*>(scene);
                    auto vt = *reinterpret_cast<uintptr_t* const*>(scene);
                    note("ptr: {} p{} {} route {} pointer {} {} vtable {:X} slot25 {:X}", what, sub + 1, name, route, short(s->mCurrentPointerPositionX), short(s->mCurrentPointerPositionY), uintptr_t(vt) - gameBase(), vt[25] - gameBase());
                } else note("ptr: {} p{} {}", what, sub + 1, name);
            }
        };
        for (auto& [id, c] : game.getClientInstanceMap())
            if (c) logStack("client", int(id), c->getClientSceneStack().get());
        if (auto c = ll::service::getClientInstance()) logStack("main", 0, &c->getMainSceneStackInterface());
    }
    if (cmd == "gfx") { // test: the graphics mode option (1 fancy, 2 vibrant visuals), as if set in the settings
        if (auto o = gGfxOption.load()) o->set(arg, false);
        else note("gfx: option not seen yet");
    }
    if (cmd == "vvmax") note("vvmax: {}", gVvMaxPlayers = arg);
    if (cmd == "gfxdump") { // research: the client's graphics-settings object (client+0x1A40) and its vtable
        auto inGame = [](uintptr_t v) { return v > gameBase() && v < gameBase() + 0x20000000; };
        auto cl     = ll::service::getClientInstance();
        auto c      = cl ? reinterpret_cast<char*>(&*cl) : nullptr;
        if (!c) return note("gfxdump: no client");
        auto vc = *reinterpret_cast<uintptr_t**>(c);
        auto g  = *reinterpret_cast<char**>(c + 0x1A40);
        note("gfxdump: client vt {:X} slot d8 {:X}; +1A40 = {}", uintptr_t(vc) - gameBase(), vc[0xd8 / 8] - gameBase(), (void*)g);
        if (!g || IsBadReadPtr(g, 8)) return note("gfxdump: +1A40 unreadable");
        auto v = *reinterpret_cast<uintptr_t**>(g);
        if (!inGame(uintptr_t(v))) return note("gfxdump: +1A40 has no game vtable ({})", (void*)v);
        std::string line;
        for (int i = 0; i <= 0x98 / 8; ++i) line += fmt::format(" {:X}:{:X}", i * 8, v[i] - gameBase());
        note("gfxdump: settings vt {:X}:{}", uintptr_t(v) - gameBase(), line);
    }
    if (cmd == "fpswap") note("fpswap: {}", gFpSwap = arg);
    if (cmd == "cloudswap") note("cloudswap: {}", gCloudSwap = arg);
    if (cmd == "layout3") note("layout3: {}", bool(gLayout3 = arg != 0));
    if (cmd == "guiscale3") note("guiscale3: {}", gGuiScale3 = arg);
    if (cmd == "norm3") note("norm3: {}", gNorm3 = arg);
    if (cmd == "vp3") note("vp3: {}", gVp3 = arg);
    if (cmd == "fix3") note("fix3: {}", gFix3 = arg);
    if (cmd == "resize") gResize = true;
    if (cmd == "ctxgui") note("ctxgui: {}", gCtxGui = arg);
    if (cmd == "watchgui") {
        uintptr_t addr = 0;
        // "watchgui N" player N's pixel height; "watchgui N0OO" (N*1000 + offset) 8 bytes at that offset in its GuiData
        int who = arg >= 1000 ? arg / 1000 : arg, off = arg >= 1000 ? arg % 1000 : -1;
        bool onUiObj  = arg >= 10000000; // "watchgui 1000OOOO": the shared UI object + offset
        bool onClient = !onUiObj && arg >= 100000; // "watchgui N0OOOO": the client object instead (N*100000 + offset)
        if (onClient) who = arg / 100000, off = arg % 100000;
        if (onUiObj) who = 1;
        if (who > 0)
            if (auto client = ll::service::getClientInstance())
                for (auto& [sub, c] : client->getMinecraftGame().getClientInstanceMap())
                    if (c && int(sub) == who - 1)
                        if (arg >= 20000000) addr = gRrObj + (arg - 20000000);
                        else if (onUiObj) addr = *reinterpret_cast<uintptr_t*>(gameBase() + 0x128C3048) + (arg - 10000000);
                        else if (onClient) addr = uintptr_t(c.get()) + off;
                        else if (auto gui = c->getGuiData().get())
                            addr = off < 0 ? uintptr_t(&gui->mScreenSizeData) + 12 : uintptr_t(gui.get()) + off;
        armGuiWatch(addr);
    }
    if (cmd == "pxset") { // research "pxset OOHHHH": float HHHH at offset OO of players 2-4's GuiData
        int off = arg / 10000, val = arg % 10000;
        for (int i = 1; i < 4; ++i)
            if (auto g = gGuiBySub[i].load()) *reinterpret_cast<float*>(uintptr_t(g) + off) = float(val);
        note("pxset: +{:X} = {}", off, val);
    }
    if (cmd == "rres") // research "rres WWWWHHHH": the shared render size
        if (auto o = *reinterpret_cast<void**>(gameBase() + 0x128C3048)) {
            float size[2]{float(arg / 10000), float(arg % 10000)};
            (*reinterpret_cast<void (***)(void*, float*)>(o))[0xF0 / 8](o, size);
            note("rres: {}x{}", size[0], size[1]);
        }
    if (cmd == "vpp3") note("vpp3: {}", gVpp3 = arg);
    if (cmd == "vpi3") note("vpi3: {}", gVpi3 = arg);
    if (cmd == "ssd3") gSsdDone = false, note("ssd3: {}", gSsd3 = arg);
    if (cmd == "fpskip") note("fpskip: {}", gFpSkip = arg);
    if (cmd == "vvtwice") note("vvtwice: {}", gVvTwice = arg);
    if (cmd == "vvorigin") note("vvorigin: {}", gVvOrigin = arg);
    if (cmd == "vvfirst") note("vvfirst: {}", gVvFirst = arg);
    if (cmd == "vvskip") note("vvskip: {}", gVvSkip = arg);
    if (cmd == "vvswap") note("vvswap: {}", gVvSwap = arg);
    if (cmd == "vvall") patchVvAll(arg);
    if (cmd == "vv" || cmd == "vvc") { // experiment, see splitActiveDetour
        auto& sites = cmd == "vv" ? gVvSites : gVvCountSites;
        if (arg) sites.insert(uintptr_t(arg));
        else sites.clear();
        note("{}: {} caller(s) forced", cmd, sites.size());
    }
    if (cmd == "join") {
        note("adding player on controller {}", arg);
        game.addSubClientInstanceAndAssociateToUser(arg); // goes through the menu like the game's join prompt
    }
}

// A second player whose controller stays disconnected is removed, so their half of the screen does not stay frozen.
// The game reports controller (dis)connects through each client's InputHandler; we chain onto that callback.
static constexpr auto                                kRemoveAfter = std::chrono::seconds(20);
static std::map<int, std::chrono::steady_clock::time_point> gMissingSince; // controller id -> when it disconnected
static std::set<void*>                               gWatched;            // InputHandlers already chained

static void onControllerConnection(bool connected, int id) {
    note("controller {} {}", id, connected ? "connected" : "disconnected");
    if (connected) gMissingSince.erase(id);
    else gMissingSince.try_emplace(id, std::chrono::steady_clock::now());
}

static void watchConnections(IClientInstance& client) {
    auto input = client.getMinecraftInput();
    if (!input || !input->mInputHandler.get()) return;
    auto& handler = *input->mInputHandler.get();
    if (!gWatched.insert(&handler).second) return;
    auto& callback = handler.mControllerConnectionStateChangeHandler.get();
    callback       = [old = std::move(callback)](IClientInstance& c, bool connected, int id) {
        if (old) old(c, connected, id);
        onControllerConnection(connected, id);
    };
}

static std::mutex    gPlayerIdsLock;
static std::set<int> gPlayerIds; // controller ids that have a player, refreshed once a second on the client thread

static std::atomic_bool gInWorld = false; // refreshed on the client thread, read on GameInput's thread

// Controllers that asked to join while no world was loaded (e.g. the game bringing players back when a world opens):
// they are asked who they are once the world is up, so no controller keeps its player from the last world.
static std::set<int> gAskLater; // client thread only
static void          freeFirstPad(IMinecraftGame& game, void* pad);
static void restoreFirstController(IMinecraftGame& game);
static void*         firstPlayerPad();
static std::atomic_bool  gFirstHasPad = false; // player 1 has a controller, for the pause menu (poll loop)
static Player*       serverPlayer(SubClientId sub);
static std::string   tr(std::string const& key, std::vector<std::string> const& params = {});
static bool          everyonePaused();

static std::atomic<int> gSecondsLeft = -1; // shown in the "controller lost" prompt; -1 when nobody is leaving

static std::vector<void*> gamepadsOf(GameCorePlayerInput& input);

static void checkControllers(IMinecraftGame& game) {
    auto now  = std::chrono::steady_clock::now();
    int  left = -1;
    // A slot that has a controller again is not missing one, whatever older events said (a new player may have
    // joined on a slot whose earlier controller was unplugged long ago).
    if (auto handler = controllerHandler()) {
        std::lock_guard lock(*handler->mPlayerInputsLock);
        for (auto& [id, input] : *handler->mPlayerInputs)
            if (!gamepadsOf(input).empty()) gMissingSince.erase(id);
    }
    {
        std::lock_guard lock(gPlayerIdsLock);
        gPlayerIds.clear();
        for (auto& [sub, client] : game.getClientInstanceMap())
            if (client) gPlayerIds.insert(client->getControllerId());
    }
    for (auto& [sub, client] : game.getClientInstanceMap()) {
        if (!client) continue;
        watchConnections(*client);
        if (sub == SubClientId::PrimaryClient) continue;
        auto lost = gMissingSince.find(client->getControllerId());
        if (lost != gMissingSince.end()) {
            auto secs = int(std::chrono::duration_cast<std::chrono::seconds>(kRemoveAfter - (now - lost->second)).count());
            if (secs >= 0 && (left < 0 || secs < left)) left = secs;
        }
        if (lost != gMissingSince.end() && now - lost->second > kRemoveAfter) {
            note("player {}: no controller for {} s, removed", int(sub) + 1, kRemoveAfter.count());
            gMissingSince.erase(lost);
            client->requestLeaveGameAsync(); // what the player's own "Save & Leave" does
        }
    }
    gSecondsLeft = left;

}

// While a new controller's player is still being chosen, the stand-in player that holds its part of the screen is
// hidden: no "joined"/"left"/"edited the character appearance" chat lines, invisible, and it cannot be hurt.
static std::atomic<std::chrono::steady_clock::rep> gQuietUntil = 0;
static void quietFor(std::chrono::seconds s) { gQuietUntil = (std::chrono::steady_clock::now() + s).time_since_epoch().count(); }

static bool isQuietJoinMessage(Packet const& packet) {
    if (std::chrono::steady_clock::now().time_since_epoch().count() > gQuietUntil || packet.getId() != MinecraftPacketIds::Text)
        return false;
    auto& body = *static_cast<TextPacket const&>(packet).mBody;
    auto  msg  = std::get_if<TextPacketPayload::MessageAndParams>(&body);
    // joined, left, and "edited the character appearance" (skin) lines
    return msg && msg->mMessage->find("multiplayer.player.") != std::string::npos;
}

// Why the world sends a player away (a split-screen player is sometimes dropped as it joins; the reason was unknown).
LL_AUTO_TYPE_INSTANCE_HOOK(KickReasonHook, ll::memory::HookPriority::Normal, ServerNetworkHandler,
                           &ServerNetworkHandler::disconnectClientWithMessage, void, NetworkIdentifier const& id, SubClientId subId,
                           Connection::DisconnectFailReason reason, std::string const& message, std::optional<std::string> filtered) {
    note("world: player {} sent away, reason {} '{}'", int(subId) + 1, int(reason), message);
    origin(id, subId, reason, message, std::move(filtered));
}
LL_AUTO_TYPE_INSTANCE_HOOK(KickHook, ll::memory::HookPriority::Normal, ServerNetworkHandler, &ServerNetworkHandler::disconnectClient,
                           void, NetworkIdentifier const& id, SubClientId const subId, Connection::DisconnectFailReason const reason) {
    note("world: player {} disconnected by the world, reason {}", int(subId) + 1, int(reason));
    origin(id, subId, reason);
}

LL_AUTO_TYPE_INSTANCE_HOOK(QuietBroadcastHook, ll::memory::HookPriority::Normal, LoopbackPacketSender,
                           &LoopbackPacketSender::$sendBroadcast, void, Packet const& packet) {
    if (!isQuietJoinMessage(packet)) origin(packet);
}

LL_AUTO_TYPE_INSTANCE_HOOK(QuietSendHook, ll::memory::HookPriority::Normal, LoopbackPacketSender,
                           &LoopbackPacketSender::$sendToClients, void,
                           std::vector<NetworkIdentifierWithSubId> const& ids, Packet const& packet) {
    if (!isQuietJoinMessage(packet)) origin(ids, packet);
}

// Spectator mode: the other players do not see it, nothing can hurt it and it shows no effect icons. The game mode
// it had is kept in a tag on the player itself, so it is saved with the world: a player that leaves (or is saved)
// while hidden gets its own mode back the next time it is in the world (see restoreHidden in the poll loop).
static constexpr std::string_view kModeTag = "splitscreen_mode_";

static std::optional<std::string> modeTag(Player& player) {
    for (auto& tag : player.getTags())
        if (tag.starts_with(kModeTag)) return tag;
    return std::nullopt;
}

static void hideStandIn(Player& player, bool hide) {
    if (!hide) {
        if (auto tag = modeTag(player)) {
            player.setPlayerGameType(GameType(std::stoi(tag->substr(kModeTag.size()))));
            player.removeTag(*tag);
        }
        return;
    }
    if (!modeTag(player)) {
        auto mode = player.getPlayerGameType();
        if (mode == GameType::Spectator) // already hidden by an older version: take the world's mode
            if (auto level = ll::service::getLevel()) mode = level->getDefaultGameType();
        player.addTag(std::string(kModeTag) + std::to_string(int(mode)));
    }
    player.setPlayerGameType(GameType::Spectator);
}

// Which player each open pause menu belongs to: a pause menu is created just before it shows, so the poll loop gives
// the newest unclaimed one to the next player whose screen turns into a pause menu.
static std::recursive_mutex   gPauseLock;
static std::vector<void*>     gUnclaimedPause;
static std::map<void*, int>   gPauseOwner;

static void claimPauseMenus(std::map<SubClientId, std::shared_ptr<IClientInstance>> const& clients) {
    static std::map<int, bool> wasPaused;
    // read the screens first: asking for one can create a pause menu, whose hook takes gPauseLock
    std::map<int, bool> pausedNow;
    for (auto& [sub, other] : clients) pausedNow[int(sub)] = other && other->getTopScreenName().find("pause") != std::string::npos;
    std::lock_guard lock(gPauseLock);
    for (auto& [sub, paused] : pausedNow) {
        if (paused && !wasPaused[sub] && !gUnclaimedPause.empty()) {
            // the newest one: the game also makes pause menus ahead of time (e.g. while a world loads)
            gPauseOwner[gUnclaimedPause.back()] = sub;
            gUnclaimedPause.clear();
        }
        wasPaused[sub] = paused;
    }
}

// Players in the game now. The pause menu asks on the client thread, which owns this map; the poll loop's count goes
// stale while a one-player world is paused.
static int playersNow() {
    auto client = ll::service::getClientInstance();
    return client ? int(client->getMinecraftGame().getClientInstanceMap().size()) : 1;
}

// Closes `who`'s pause menu, then runs `next`: while it is open the world may be paused, so menus (forms) do not
// arrive and the game holds back its own prompts. Called from a button, on the client thread: the pop is asked for at
// once, because the mod's delayed tasks only run again once the world runs.
static void closePauseThen(int who, std::function<void()> next) {
    auto paused = [who]() -> std::shared_ptr<IClientInstance> {
        auto client = ll::service::getClientInstance();
        if (!client) return nullptr;
        auto clients = client->getMinecraftGame().getClientInstanceMap();
        auto it      = clients.find(SubClientId(who));
        return it != clients.end() && it->second && it->second->getTopScreenName().find("pause") != std::string::npos
                 ? it->second
                 : nullptr;
    };
    if (auto c = paused()) popIfTop(c->getClientSceneStack(), "pause_screen");
    ll::thread::ClientThreadExecutor::getDefault().executeAfter(
        [who, paused, next] {
            // player 1's pause menu can sit on the window's main stack instead (only player 1's: the main stack holds
            // player 1's screens)
            // Only ever pop the pause menu there: popping player 1's HUD off it made the game crash when a player
            // left (it reads that stack's top screen), and popping the toast screen hid every toast.
            if (auto c = who == 0 ? paused() : nullptr) popIfTop(c->getMainSceneStack(), "pause_screen");
            ll::thread::ClientThreadExecutor::getDefault().executeAfter(next, std::chrono::milliseconds(300));
        },
        std::chrono::milliseconds(200)
    );
}

// The pause menu's "Split screen" button (added by the mod's resource pack) sends "button.splitscreen_menu".
LL_AUTO_TYPE_INSTANCE_HOOK(
    PauseButtonHook,
    ll::memory::HookPriority::Normal,
    PauseScreenController,
    &PauseScreenController::$ctor,
    void*,
    std::shared_ptr<PauseScreenModel> model,
    bool                              overlaySocialDrawerOnce
) {
    auto result = origin(std::move(model), overlaySocialDrawerOnce);
    {
        std::lock_guard lock(gPauseLock);
        gUnclaimedPause.push_back(this);
    }
    note("pause menu opened: Split screen button ready");
    // read from values the poll loop keeps up to date: the UI asks often, and must never wait on the game's locks
    bindBool(StringHash("#splitscreen_many_players"), [] { return playersNow() > 1; }, [] { return true; });
    bindBool(StringHash("#splitscreen_free_controller"), [] { return playersNow() == 1 && gFirstHasPad; }, [] { return true; });
    // One plain bool for the gap before the buttons: an "(#a or #b)" binding expression made the game's UI layout
    // loop forever when the pause menu opened with two players.
    bindBool(
        StringHash("#splitscreen_any_button"),
        [] { return playersNow() > 1 || gFirstHasPad; },
        [] { return true; }
    );
    registerButtonPressedHandler(_getNameId("button.splitscreen_free_controller"), [](UIPropertyBag*) {
        // only shown to player 1 alone: the controller is taken at once (a stick held a moment later would keep
        // moving player 1), then the pause menu closes
        auto client = ll::service::getClientInstance();
        if (auto pad = firstPlayerPad(); client && pad) freeFirstPad(client->getMinecraftGame(), pad);
        closePauseThen(0, [] {});
        return ui::ViewRequest::None;
    });
    return result;
}

// The game's "controller lost" prompt reads this text; add how long until that player is removed.
LL_AUTO_TYPE_INSTANCE_HOOK(
    LostControllerTextHook,
    ll::memory::HookPriority::Normal,
    Localization,
    &Localization::get,
    bool,
    std::string const&              id,
    std::string&                    out,
    std::vector<std::string> const& params
) {
    bool found = origin(id, out, params);
    if (int left = gSecondsLeft; found && left >= 0 && id == "gamepad_disconnect.reconnectController")
        out += "\n\n" + tr("splitscreen.lost.leaves", {std::to_string(left)});
    return found;
}

// The game's own table of which input devices belong to which player (controller id).
static GameControllerHandler_GameCore* controllerHandler() {
    auto platform = ll::service::getAppPlatform();
    if (!platform) return nullptr;
    auto& gameCore = static_cast<AppPlatform_GameCore&>(*platform);
    auto  core     = gameCore.mPlatformGameCore.get();
    return core ? core->mGameControllerHandler_Shim.get() : nullptr;
}

// shortcut: GameCoreGamepadSupport has no layout in LeviLamina; a vector of 0x30-byte entries starting with the device
// pointer is read from the 1.26.60 code. Only used for the diagnostic dump.
static std::vector<void*> gamepadsOf(GameCorePlayerInput& input) {
    std::vector<void*> out;
    auto support = reinterpret_cast<uint8_t* const*>(input.mGamepadSupport.get());
    if (!support) return out;
    for (auto e = support[0]; e && e < support[1]; e += 0x30) out.push_back(*reinterpret_cast<void**>(e));
    return out;
}

// "vid:pid" of a GameInput device (IGameInputDevice::GetDeviceInfo, vtable slot 3; the info starts with vendor and
// product id).
static std::string deviceName(void* device) {
    using GetInfo     = long (*)(void*, uint16_t const**);
    uint16_t const* info = nullptr;
    auto            fn   = reinterpret_cast<GetInfo>((*reinterpret_cast<void***>(device))[3]);
    if (fn(device, &info) < 0 || !info) return fmt::format("{}", device);
    return fmt::format("{:04X}:{:04X}", info[0], info[1]);
}

static void dumpPlayers(IMinecraftGame& game) {
    if (auto handler = controllerHandler()) {
        std::unique_lock lock(*handler->mPlayerInputsLock, std::try_to_lock);
        if (!lock) return note("pads: table busy, try again");
        for (auto& [id, input] : *handler->mPlayerInputs)
            note("pads: controller {}: state {}, gamepad support {}, gamepads {}, keyboard {}, mouse {}, user {}, can join {}", id,
                 int(input.mConnectionState), bool(input.mGamepadSupport), [&] {
                     std::vector<std::string> names;
                     for (auto d : gamepadsOf(input)) names.push_back(deviceName(d));
                     return fmt::format("{}", fmt::join(names, " "));
                 }(), bool(input.mKeyboardSupport),
                 bool(input.mMouseSupport), *reinterpret_cast<void* const*>(&input.mMappedUser),
                 game.canAddSplitscreenSubClient(id));
    note("pads: split screen join enabled {}", game.isSplitscreenJoinEnabled());
    } else note("pads: controller table not found");
    for (auto& [sub, client] : game.getClientInstanceMap())
        if (client)
            note("pads: player {} uses controller {}", int(sub) + 1, client->getControllerId());
    for (auto& [sub, client] : game.getClientInstanceMap())
        if (client) {
            auto names = [](auto const& stack) { return fmt::format("{}", fmt::join(stack->getScreenNames(), ", ")); };
            note("pads: player {} screens: main [{}], client [{}]", int(sub) + 1, names(client->getMainSceneStack()),
                 names(client->getClientSceneStack()));
        }
}

// ---- Watchdog: when the game's main thread stops for 4 s, write where it is stuck into the log ----
static std::atomic<int64_t> gHeartbeat       = 0; // steady-clock milliseconds of the last poll
static std::atomic<DWORD>   gClientThreadId  = 0;

static int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

static std::string describeAddress(uintptr_t address) {
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(address), &module))
        return fmt::format("{:X}", address);
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(module, path, MAX_PATH);
    auto name = std::filesystem::path(path).filename().string();
    auto text = fmt::format("{}+{:X}", name, address - reinterpret_cast<uintptr_t>(module));
    if (name == "SplitScreenMod.dll" || name.starts_with("LeviLamina"))
        text += " " + ll::utils::stacktrace_utils::toString(ll::StacktraceEntry(reinterpret_cast<void*>(address)));
    return text;
}

static void watchdog() {
    bool reported = false;
    for (;;) {
        Sleep(1000);
        auto beat = gHeartbeat.load();
        DWORD id  = gClientThreadId.load();
        if (!beat || !id) continue;
        auto stuck = nowMs() - beat;
        if (stuck < 4000) {
            reported = false;
            continue;
        }
        if (reported) continue;
        // our poll also stops while a one-player world is paused; only a window Windows calls hung is stuck
        bool hung = false;
        EnumWindows(
            [](HWND window, LPARAM out) {
                DWORD pid = 0;
                GetWindowThreadProcessId(window, &pid);
                if (pid == GetCurrentProcessId() && IsWindowVisible(window) && IsHungAppWindow(window))
                    *reinterpret_cast<bool*>(out) = true;
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&hung)
        );
        if (!hung) continue;
        reported = true;
        HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, id);
        if (!thread) continue;
        std::vector<uintptr_t> frames;
        if (SuspendThread(thread) != DWORD(-1)) {
            CONTEXT context{};
            context.ContextFlags = CONTEXT_FULL;
            if (GetThreadContext(thread, &context))
                for (int i = 0; i < 48 && context.Rip; ++i) {
                    frames.push_back(context.Rip);
                    DWORD64 base  = 0;
                    auto    entry = RtlLookupFunctionEntry(context.Rip, &base, nullptr);
                    if (!entry) { // a leaf function: the return address is on top of the stack
                        context.Rip = *reinterpret_cast<DWORD64*>(context.Rsp);
                        context.Rsp += 8;
                        continue;
                    }
                    void*   handlerData = nullptr;
                    DWORD64 frame       = 0;
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, entry, &context, &handlerData, &frame, nullptr);
                }
            ResumeThread(thread);
        }
        CloseHandle(thread);
        note("watchdog: the game's main thread has been stuck for {} s, at:", stuck / 1000);
        for (auto frame : frames) note("watchdog:   {}", describeAddress(frame));
    }
}

// ---- Three players: the game lays out quarters and leaves one black. Player 1 gets that half of the screen (the
// whole top when top and bottom, the whole left side by side); players 2 and 3 share the other half. ----
// IClientInstance::calculateViewPortModifiers, hooked at the function itself (the HUD calls it directly). Instance
// methods return structs through a hidden pointer passed after `this`.
struct ViewRect {
    float x, y, width, height; // fractions of the window
};
using ViewportFn = ViewRect* (*)(void*, ViewRect*, SubClientId, uint64_t, int);
static std::atomic<ll::memory::FuncPtr> gViewportOriginal = nullptr; // read on the render thread
static ViewRect                         gRects[4]{};                // each player's part with three players

static thread_local bool gGameRects = false;
static ViewRect* viewportDetour(void* self, ViewRect* out, SubClientId id, uint64_t count, int direction) {
    reinterpret_cast<ViewportFn>(gViewportOriginal.load())(self, out, id, count, direction);
    { // research: every caller with its count, once
        static std::set<std::string> seen;
        static std::mutex            m;
        auto line = fmt::format("viewport call: player {} count {} dir {} from {:X}", int(id) + 1, count, direction, uintptr_t(_ReturnAddress()) - gameBase());
        std::lock_guard lock(m);
        if (seen.insert(line).second) note("{}", line);
    }
    // the game's pass for the empty fourth quarter (88891D) draws over the bottom right, where player 3 now is:
    // move it past the window's bottom right corner, a few pixels big (VV crashes on a 1x1 view: no exposure mip levels)
    if (count == 4 && gSplitCount == 3 && gLayout3 && gFix3 & 4 && uintptr_t(_ReturnAddress()) - gameBase() == 0x88891D) {
        *out = {1.f, 1.f, 0.01f, 0.01f};
        return out;
    }
    // two or four players: the game's own halves or quarters, unless the screen picker moved someone
    bool counted = int(count) == std::popcount(unsigned(gPresent.load()));
    if (count == 2) gDirection = direction;
    if ((count == 2 || count == 4) && counted && customCells(gPresent)) {
        if (Part p; arrangedPart(int(id), p)) *out = {p.x, p.y, p.w, p.h};
        return out;
    }
    if (count != 3 || !gLayout3) return out;
    gDirection = direction;
    if (gGameRects) return out; // the game's own sizing runs with its quarters (see sizeDetour)
    { // research "vp3 mask": which callers get the new layout (1 the per-player sizing 65AAABA, 2 E9A3B9, 4 the rest)
        auto from = uintptr_t(_ReturnAddress()) - gameBase();
        int  bit  = from == 0x65AAABA ? 1 : from == 0xE9A3B9 ? 2 : 4;
        if (!(gVp3 & bit)) return out;
        if (bit == 1 && !(gVpp3 & (1 << (int(id) & 3)))) return out; // research "vpp3 mask": players (bit 0 = player 1) at the sizing step
    }
    gDirection = direction;
    // which player is which, from the game's quarter: top-left, top-right, bottom-left
    int  slot     = out->y >= 0.5f ? 2 : out->x >= 0.5f ? 1 : 0;
    bool vertical = direction == 1;
    if (Part p; counted && arrangedPart(int(id), p)) *out = {p.x, p.y, p.w, p.h}; // as chosen in the screen picker
    else if (slot == 0) *out = vertical ? ViewRect{0, 0, 0.5f, 1} : ViewRect{0, 0, 1, 0.5f};
    else if (vertical) *out = {0.5f, slot == 1 ? 0.f : 0.5f, 0.5f, 0.5f};
    else *out = {slot == 1 ? 0.f : 0.5f, 0.5f, 0.5f, 0.5f};
    gRects[int(id) & 3] = *out;
    { // research: each player's part and who asks for it, once
        static std::set<std::string> seen;
        static std::mutex            m;
        auto line = fmt::format("viewport: player {} from {:X}: {} {} {} {}", int(id) + 1, uintptr_t(_ReturnAddress()) - gameBase(), out->x, out->y, out->width, out->height);
        std::lock_guard lock(m);
        if (seen.insert(line).second) note("{}", line);
    }
    return out;
}

// The HUD sizes itself from IClientInstance::getNormalizedViewportSize, which has its own idea of the 3-player layout.
// It multiplies the viewport by this along the axis the game never splits in the chosen direction (height side by
// side, width top and bottom), so that axis stays 1 or the HUD shrinks to half its part.
struct Size2 {
    float x, y;
};
static std::atomic<ll::memory::FuncPtr> gNormSizeOriginal = nullptr;
static Size2* normSizeDetour(IClientInstance* self, Size2* out) {
    reinterpret_cast<Size2* (*)(IClientInstance*, Size2*)>(gNormSizeOriginal.load())(self, out);
    // three players by the game's own count (some viewport requests use another count, which made the HUD flicker)
    if (gSplitCount != 3 || !gLayout3) return out;
    // every part is half the window across the split axis: player 1's half, the others' quarters (their HUD was laid
    // out at half their width when they kept the game's 0.5 x 0.5)
    // research "norm3 N": 0 the game's own, 1 half the window across the split for everyone, 2 player 1 a quarter (the
    // others the game's own), 3 a quarter for everyone
    int sub = int(self->getClientSubId());
    switch (int(gNorm3)) {
    case 0: break;
    case 2: if (sub == 0) *out = {0.5f, 0.5f}; break;
    case 3: *out = {0.5f, 0.5f}; break;
    default: *out = gDirection == 1 ? Size2{0.5f, 1} : Size2{1, 0.5f};
    }
    return out;
}

// The game's per-player sizing (65AAA00, found with Ghidra: interface size, screen size data, viewport, screens).
// Given player 1's half, it left the HUD of players 2 and 3 at half their part (and none for a player in the bottom
// right quarter); something it shares between players follows player 1. So it runs with the game's quarters, and
// afterwards each player's viewport and screen size data are moved to the three-player layout.
static ll::memory::FuncPtr gSizeOriginal = nullptr;
static void sizeDetour(IClientInstance* self, Vec2 const* screen, Vec2 const* safe) {
    bool fix = (gFix3 & 1) && gSplitCount == 3 && gLayout3;
    gGameRects = fix;
    reinterpret_cast<void (*)(IClientInstance*, Vec2 const*, Vec2 const*)>(gSizeOriginal)(self, screen, safe);
    gGameRects = false;
    if (!fix) return;
    auto  info = self->getViewportInfo();
    float W = screen->x, H = screen->y;
    // which quarter the game gave: top-left, top-right, bottom-left
    int   slot = info.offset->y >= H * 0.25f ? 2 : info.offset->x >= W * 0.25f ? 1 : 0;
    bool  vertical = gDirection == 1;
    ViewRect r = slot == 0   ? (vertical ? ViewRect{0, 0, 0.5f, 1} : ViewRect{0, 0, 1, 0.5f})
               : vertical    ? ViewRect{0.5f, slot == 1 ? 0.f : 0.5f, 0.5f, 0.5f}
                             : ViewRect{slot == 1 ? 0.f : 0.5f, 0.5f, 0.5f, 0.5f};
    if (Part p; std::popcount(unsigned(gPresent.load())) == 3 && arrangedPart(int(self->getClientSubId()), p)) r = {p.x, p.y, p.w, p.h};
    // whole pixels, as the game's own sizing gives
    info.size->x = std::floor(W * r.width), info.size->y = std::floor(H * r.height);
    info.offset->x = std::floor(W * r.x), info.offset->y = std::floor(H * r.y);
    self->setViewportInfo(info);
    if (gFix3 & 2)
        if (auto gui = self->getGuiData().get()) {
            float scale = gui->mGuiScale > 0 ? float(gui->mGuiScale) : 1.f;
            float d[6]{W, H, info.size->x, info.size->y, std::floor(info.size->x / scale), std::floor(info.size->y / scale)};
            // research: the interface of every player is drawn on one canvas of player 1's pixel size, then stretched over
            // each player's part. 16: players 2 and 3 say the half's pixel size (their interface fills the canvas);
            // 32: player 1 says a quarter's pixel size with the half's interface size (squeezed on the canvas, stretched back)
            bool half = r.width > 0.5f || r.height > 0.5f;
            float halfW = gDirection == 1 ? std::floor(W * 0.5f) : W, halfH = gDirection == 1 ? H : std::floor(H * 0.5f);
            if (gFix3 & 16 && !half) d[2] = halfW, d[3] = halfH;
            if (gFix3 & 32 && half) (gDirection == 1 ? d[3] : d[2]) = std::floor((gDirection == 1 ? H : W) * 0.5f);
            if (gFix3 & 8) { // the sizes only, without the game's "screen size changed" notice (it is shared: it shrank the others' HUD)
                auto at = reinterpret_cast<float*>(&gui->mScreenSizeData);
                for (int i = 0; i < 6; ++i) at[i] = d[i];
            } else reinterpret_cast<void (*)(void*, float const*)>(gameBase() + 0xE96F30)(gui, d);
        }
    static std::set<std::string> seen;
    auto line = fmt::format("size3: player {} moved to {} {} {} {}", int(self->getClientSubId()) + 1, r.x, r.y, r.width, r.height);
    if (seen.insert(line).second) note("{}", line);
}

// Each player's frame (4E0B490, found with a data breakpoint and Ghidra) shares one render context: +0x74 holds the
// player being drawn, +0xA0 a GuiData that is always player 1's. Its pixel size sets the hand camera's aspect (4E0F610)
// and a full-screen pass (53BF9C0), so players 2 and 3 were drawn with player 1's size. Point it at the drawn player's.

static std::atomic<uintptr_t> gCtx{0}; // the shared render context, seen by frameDetour   // each player's GuiData, kept by the client thread
static ll::memory::FuncPtr gFrameOriginal = nullptr;
static uintptr_t frameDetour(Args8 a, Args8 ctx, Args8 c, Args8 d, Args8 e, Args8 f, Args8 g, Args8 h) {
    auto call = [&] { return reinterpret_cast<uintptr_t (*)(Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8)>(gFrameOriginal)(a, ctx, c, d, e, f, g, h); };
    gCtx = ctx;
    if (!gCtxGui || !ctx) return call();
    auto  slot = reinterpret_cast<void**>(ctx + 0xA0);
    int   who  = *reinterpret_cast<uint8_t*>(ctx + 0x74);
    void* own  = who < 4 ? gGuiBySub[who].load() : nullptr;
    { // research: once per player
        static std::set<int> seen;
        static std::mutex    m;
        std::lock_guard      lock(m);
        if (seen.insert(who).second) note("frame: player {} context gui {} own {}", who + 1, *slot, own);
    }
    // the shared UI object (global 0x1528C3048, given player 1's pixel size by the resize handler 947630 through its
    // slot 0xF0): give it the drawn player's size around its frame
    void* uiObj = (gFix3 & 384) && own ? *reinterpret_cast<void**>(gameBase() + 0x128C3048) : nullptr;
    auto  setUi = [&](void* gui) {
        uint64_t size = *reinterpret_cast<uint64_t*>(uintptr_t(gui) + 0x48);
        (*reinterpret_cast<void (***)(void*, uint64_t*)>(uiObj))[0xF0 / 8](uiObj, &size);
    };
    if (static bool once = false; !once && gGuiBySub[0].load())
        if (auto o = *reinterpret_cast<void***>(gameBase() + 0x128C3048)) {
            once = true;
            note("uiobj: {} vtable {:X} slot F0 {:X}", (void*)o, uintptr_t(*o) - gameBase(), uintptr_t((*reinterpret_cast<void***>(o))[30]) - gameBase());
        }
    if (uiObj && gGuiBySub[0].load() && (who != 0 || (gFix3 & 256))) setUi(own);
    uintptr_t r;
    if (!own || *slot == own) r = call();
    else {
        void* was = *slot;
        *slot     = own;
        r         = call();
        *slot     = was;
    }
    if (uiObj && gGuiBySub[0].load() && who != 0 && !(gFix3 & 256)) setUi(gGuiBySub[0].load());
    return r;
}

// research: the render-resolution holder the frame end fills from the shared UI object (C28CB10)
static ll::memory::FuncPtr   gRrOriginal = nullptr;
static void rrDetour(Args8 a, Args8 b, Args8 c, Args8 d, Args8 e, Args8 f, Args8 g) {
    if (!gRrObj.exchange(a)) note("render resolution holder: {:X} size {}x{}", a, reinterpret_cast<short*>(d)[0], reinterpret_cast<short*>(d)[1]);
    reinterpret_cast<void (*)(Args8, Args8, Args8, Args8, Args8, Args8, Args8)>(gRrOriginal)(a, b, c, d, e, f, g);
}

// One player's whole frame, world and interface (53FB910): after it, the shared UI object gets player 1's size back
static ll::memory::FuncPtr gPlayerFrameOriginal = nullptr;
static uintptr_t playerFrameDetour(Args8 a, Args8 b, Args8 c, Args8 d, Args8 e, Args8 f, Args8 g, Args8 h) {
    auto r = reinterpret_cast<uintptr_t (*)(Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8)>(gPlayerFrameOriginal)(a, b, c, d, e, f, g, h);
    if ((gFix3 & 1024) && gGuiBySub[0].load())
        if (auto uiObj = *reinterpret_cast<void**>(gameBase() + 0x128C3048)) {
            uint64_t size = *reinterpret_cast<uint64_t*>(uintptr_t(gGuiBySub[0].load()) + 0x48);
            (*reinterpret_cast<void (***)(void*, uint64_t*)>(uiObj))[0xF0 / 8](uiObj, &size);
        }
    return r;
}

// The interface's projection (4CA9D50, found the same way) is built from the shared context's GuiData too: players 2
// and 3's HUD was projected with player 1's interface size (half of it with player 1 on a half).
static ll::memory::FuncPtr gUiProjOriginal = nullptr;
// the game's thread-local "current client" scope (TLS + 0xCE8, set by 18D7760): its value, or 0
static uintptr_t currentScope() {
    static uint32_t* index = [] {
        auto base = gameBase();
        auto dos  = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
        auto nt   = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        auto dir  = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS];
        auto tls  = reinterpret_cast<IMAGE_TLS_DIRECTORY64*>(base + dir.VirtualAddress);
        return reinterpret_cast<uint32_t*>(tls->AddressOfIndex);
    }();
    auto blocks = reinterpret_cast<uintptr_t*>(__readgsqword(0x58));
    auto block  = blocks ? blocks[*index] : 0;
    return block ? *reinterpret_cast<uintptr_t*>(block + 0xCE8) : 0;
}
// 6607B50 (from 531324D) builds another interface projection from the shared context's GuiData: same swap
static ll::memory::FuncPtr gUiPassOriginal = nullptr;
static uintptr_t uiPassDetour(Args8 a, Args8 b, Args8 c, Args8 d, Args8 e, Args8 f, Args8 g, Args8 h) {
    auto call = [&] { return reinterpret_cast<uintptr_t (*)(Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8)>(gUiPassOriginal)(a, b, c, d, e, f, g, h); };
    uintptr_t ctx = gCtx;
    if (!gCtxGui || !ctx) return call();
    auto  slot = reinterpret_cast<void**>(ctx + 0xA0);
    int   who  = *reinterpret_cast<uint8_t*>(ctx + 0x74);
    if (int m = gCtxGui; m >= 20) who = m - 20; // research "ctxgui 2N": always player N+1 here
    else if (m >= 10) return call();
    void* own  = who < 4 ? gGuiBySub[who].load() : nullptr;
    {
        static std::set<std::string> seen;
        static std::mutex            m;
        auto line = fmt::format("uipass: a {:X} who {} scope {:X} clients {} {} {}", a, who, currentScope(), gClientBySub[0].load(),
                                gClientBySub[1].load(), gClientBySub[2].load());
        std::lock_guard lock(m);
        if (seen.size() < 30 && seen.insert(line).second) note("{}", line);
    }
    if (!own || *slot == own) return call();
    void* was = *slot;
    *slot     = own;
    auto r    = call();
    *slot     = was;
    return r;
}
// Ore UI's OreUI::View::render (52CDD40) draws its page as wide as its pixels / the shared context's interface size, which
// was player 1's: another player's page came out smaller or larger than its part. Same swap.
static ll::memory::FuncPtr gOreRenderOriginal = nullptr;
static void oreRenderDetour(uintptr_t view, uintptr_t ctx) {
    auto  call = [&] { reinterpret_cast<void (*)(uintptr_t, uintptr_t)>(gOreRenderOriginal)(view, ctx); };
    auto  slot = reinterpret_cast<void**>(ctx + 0xA0);
    int   who  = *reinterpret_cast<uint8_t*>(ctx + 0x74);
    void* own  = who < 4 ? gGuiBySub[who].load() : nullptr;
    if (!own || *slot == own) return call();
    void* was = *slot;
    *slot     = own;
    call();
    *slot = was;
}
// The crosshair is drawn every frame, straight on the screen, while the rest of the HUD is redrawn for one player per frame
// and kept. The renderer (BBC91B0) takes one interface projection per frame, the one of the player being redrawn, and uses
// it for every player's view (made by BC55D90, called at BBC9733): with different interface sizes the crosshairs jumped
// between two places. Give each view the projection of its own player's interface size, as last drawn by uiProjDetour.
static std::atomic<uint64_t>  gUiSizeBySub[4]{}; // two floats: interface width and height
static ll::memory::FuncPtr    gMakeViewOriginal = nullptr;
static uintptr_t makeViewDetour(Args8 out, Args8 rect, Args8 camera, Args8 view, Args8 proj, Args8 f, Args8 g, Args8 h, Args8 i) {
    float own[16];
    if (uintptr_t(_ReturnAddress()) - gameBase() == 0xBBC9738) {
        auto who  = *reinterpret_cast<uint8_t const*>(camera - 0x18); // the camera's id: the player
        auto size = who < 4 ? std::bit_cast<std::array<float, 2>>(gUiSizeBySub[who].load()) : std::array<float, 2>{};
        if (size[0] > 0 && size[1] > 0) {
            std::memcpy(own, reinterpret_cast<void const*>(proj), sizeof(own));
            own[0] = 2 / size[0], own[5] = -2 / size[1];
            proj = uintptr_t(own);
        }
    }
    return reinterpret_cast<uintptr_t (*)(Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8)>(gMakeViewOriginal)(out, rect, camera, view, proj, f, g, h, i);
}
// The interface's clip areas (a scrolling list's) are turned into window pixels with the shared context's interface size,
// which is player 1's: with another size, other players' lists were cut short. The drawn player's own is lent to it.
template <class F>
static void withOwnGui(MinecraftUIRenderContext& self, F&& call) {
    auto  ctx  = uintptr_t(&self.mScreenContext);
    auto  slot = reinterpret_cast<void**>(ctx + 0xA0);
    int   who  = *reinterpret_cast<uint8_t*>(ctx + 0x74);
    void* own  = who < 4 ? gGuiBySub[who].load() : nullptr;
    void* was  = *slot;
    if (own) *slot = own;
    call();
    *slot = was;
}
static ll::memory::FuncPtr gScissorOriginal = nullptr, gClipOriginal = nullptr;
static void scissorDetour(MinecraftUIRenderContext& self, RectangleArea const& rect) {
    withOwnGui(self, [&] { reinterpret_cast<void (*)(MinecraftUIRenderContext&, RectangleArea const&)>(gScissorOriginal)(self, rect); });
}
static void clipDetour(MinecraftUIRenderContext& self, RectangleArea const& rect) {
    withOwnGui(self, [&] { reinterpret_cast<void (*)(MinecraftUIRenderContext&, RectangleArea const&)>(gClipOriginal)(self, rect); });
}
static void uiProjDetour(uintptr_t ctx) {
    auto call = [&] { reinterpret_cast<void (*)(uintptr_t)>(gUiProjOriginal)(ctx); };
    if (!gCtxGui || !ctx) return call();
    auto  slot = reinterpret_cast<void**>(ctx + 0xA0);
    int   who  = *reinterpret_cast<uint8_t*>(ctx + 0x74);
    if (int m = gCtxGui; m >= 10 && m < 20) who = m - 10; // research "ctxgui 1N": always player N+1 here
    else if (m >= 20) return call();
    void* own  = who < 4 ? gGuiBySub[who].load() : nullptr;
    { // research: what each call sees, the first 12 distinct
        static std::set<std::string> seen;
        static std::mutex            m;
        auto line = fmt::format("uiproj: ctx {:X} who {} gui {} own {}", ctx, who, *slot, own);
        std::lock_guard lock(m);
        if (seen.size() < 12 && seen.insert(line).second) note("{}", line);
    }
    if (own) gUiSizeBySub[who] = *reinterpret_cast<uint64_t const*>(uintptr_t(own) + 0x50);
    // the shared UI object (see frameDetour) gets the drawn player's pixel size for this projection, then player 1's back
    auto uiObj = (gFix3 & 512) && own && gGuiBySub[0].load() ? *reinterpret_cast<void**>(gameBase() + 0x128C3048) : nullptr;
    auto setUi = [&](void* gui) {
        uint64_t size = *reinterpret_cast<uint64_t*>(uintptr_t(gui) + 0x48);
        (*reinterpret_cast<void (***)(void*, uint64_t*)>(uiObj))[0xF0 / 8](uiObj, &size);
    };
    if (uiObj) setUi(own);
    // the interface is drawn into a target of player 1's pixel size and copied 1:1, so a smaller player's projection
    // covers its share of that target: interface size * own pixels / player 1's pixels
    void* first = gGuiBySub[0].load();
    float keep[2]{};
    bool  shrink = (gFix3 & 2048) && own && first && own != first;
    auto  ui     = own ? reinterpret_cast<float*>(uintptr_t(own) + 0x50) : nullptr;
    if (shrink) {
        auto px = reinterpret_cast<float*>(uintptr_t(own) + 0x48), px1 = reinterpret_cast<float*>(uintptr_t(first) + 0x48);
        keep[0] = ui[0], keep[1] = ui[1];
        if (px1[0] > 0 && px1[1] > 0) ui[0] *= px[0] / px1[0], ui[1] *= px[1] / px1[1];
    }
    if (!own || *slot == own) call();
    else {
        void* was = *slot;
        *slot     = own;
        call();
        *slot = was;
    }
    if (shrink) ui[0] = keep[0], ui[1] = keep[1];
    if (uiObj) setUi(gGuiBySub[0].load());
}

static void pollTrigger() {
    gHeartbeat = nowMs();
    if (!gClientThreadId) {
        gClientThreadId = GetCurrentThreadId();
        std::thread(watchdog).detach();
    }
    static int tick   = 0;
    auto       client = ll::service::getClientInstance();
    gInWorld          = client && ll::service::getLevel();
    {
        uint16_t w = 0, h = 0; // players 2-4 (player 1's GuiData lives as long as the game: endFrame reads it itself)
        if (client)
            for (auto& [sub, c] : client->getMinecraftGame().getClientInstanceMap())
                if (void* gui = c && sub != SubClientId::PrimaryClient ? c->getGuiData().get() : nullptr) {
                    auto px = reinterpret_cast<float const*>(uintptr_t(gui) + 0x48);
                    w = std::max(w, uint16_t(px[0])), h = std::max(h, uint16_t(px[1]));
                }
        gOthersPx = w | uint32_t(h) << 16;
    }
    auto       window = GetForegroundWindow();
    DWORD      pid    = 0;
    GetWindowThreadProcessId(window, &pid);
    static int worldTicks = 0; // how long the world has been up, in polls
    worldTicks            = gInWorld ? worldTicks + 1 : 0;
    // The first controller is player 1's, as in the game: it works in the menus and in the world. It is freed from the
    // pause menu's button or the Split screen menu to play as someone else, and it comes back to player 1 whenever no
    // world is open (even if it was given to another player or freed), so it works in the main menu too.
    static int outsideTicks = 0;
    outsideTicks            = gInWorld ? 0 : outsideTicks + 1;
    if (client && !gInWorld && outsideTicks % 20 == 10) restoreFirstController(client->getMinecraftGame());
    if (worldTicks > 0 && worldTicks % 20 == 0)
        if (auto level = ll::service::getLevel())
            level->forEachPlayer([](Player& player) {
                int sub = int(player.getClientSubId());
                if (modeTag(player)) {
                    note("player {} was still hidden: own game mode back", sub + 1);
                    hideStandIn(player, false);
                }
                return true;
            });
    if (worldTicks > 60 && !gAskLater.empty() && !everyonePaused()) { // 3 s in: the players have spawned
        int slot = *gAskLater.begin();
        gAskLater.erase(gAskLater.begin());
        askToJoin(client->getMinecraftGame(), slot);
    }
    if (client && gInWorld) claimPauseMenus(client->getMinecraftGame().getClientInstanceMap());
    if (client && tick % 5 == 0) { // player 1 has a controller: read without waiting on the game
        if (auto handler = controllerHandler()) {
            std::unique_lock lock(*handler->mPlayerInputsLock, std::try_to_lock);
            if (lock) {
                auto& inputs = *handler->mPlayerInputs;
                gFirstHasPad = inputs.contains(0) && !gamepadsOf(inputs.at(0)).empty();
            }
        }
    }
    static std::string lastScreen; // logged so the pause check can be fixed if the game renames its screens
    if (auto top = client ? client->getTopScreenName() : std::string(); top != lastScreen) {
        note("screen: {}", lastScreen = top);
    }
    // The purchases go back to player 1's once no player has a Dressing Room screen open (each player's own screens:
    // player 1 pausing must not end another player's Dressing Room).
    if (client && tick % 10 == 0) {
        bool dressing = false;
        for (auto& [sub, other] : client->getMinecraftGame().getClientInstanceMap())
            if (other) {
                auto name = other->getTopScreenName();
                if (name.find("DressingRoom") != std::string::npos || name.find("character_creator") != std::string::npos
                    || name.find("persona") != std::string::npos)
                    dressing = true;
            }
        if (!dressing) account::own::setDressingOwner("");
    }
    static bool f9WasDown = false; // F9 writes the controller table to the log (edge-detected)
    bool        f9        = (GetAsyncKeyState(VK_F9) & 0x8000) && pid == GetCurrentProcessId();
    if (f9 && !f9WasDown && client) dumpPlayers(client->getMinecraftGame());
    f9WasDown = f9;
    // Esc closes player 1's menu (keyboard and mouse belong to player 1; the game ignores them while the menu is open)
    static bool escWasDown = false;
    bool        esc        = (GetAsyncKeyState(VK_ESCAPE) & 0x8000) && pid == GetCurrentProcessId();
    if (esc && !escWasDown && client)
        if (auto map = client->getMinecraftGame().getClientInstanceMap(); map.contains(SubClientId::PrimaryClient))
            if (auto first = map.at(SubClientId::PrimaryClient))
                if (int pad = padOfController(first->getControllerId()); pad >= 0 && overlay::isOpen(pad)) overlay::press(pad, pads::kB);
    escWasDown = esc;
    // an open player menu follows its player's part of the screen (it moves when players join or leave)
    if (client)
        for (auto it = gPlayerMenu.begin(); it != gPlayerMenu.end();) {
            if (!overlay::isOpen(it->first)) {
                it = gPlayerMenu.erase(it);
                continue;
            }
            float area[4];
            if (playerArea(client->getMinecraftGame().getClientInstanceMap(), it->second, area)) overlay::moveTo(it->first, area);
            ++it;
        }
    if (client) // a menu opened or closed: that player's interface takes the size of menus, or the HUD's
        for (auto& [sub, c] : client->getMinecraftGame().getClientInstanceMap())
            if (int i = int(sub); c && i >= 0 && i < 4) {
                bool menu = !c->getTopScreenName().starts_with("hud");
                if (gUiInMenu[i].exchange(menu) != menu && gSplitCount > 1 && gUiBigger[0][i] != gUiBigger[1][i]) resizeInterface(*c);
            }
    if (++tick % 20 == 0 && client) {
        checkControllers(client->getMinecraftGame()); // once a second
        applyReflections(int(client->getMinecraftGame().getClientInstanceMap().size())); // back on once players left
        if (gNudgeWindow > 0) {
            HWND window = nullptr;
            EnumWindows(
                [](HWND h, LPARAM out) {
                    DWORD p = 0;
                    GetWindowThreadProcessId(h, &p);
                    if (p != GetCurrentProcessId() || !IsWindowVisible(h) || GetWindow(h, GW_OWNER)) return TRUE;
                    *reinterpret_cast<HWND*>(out) = h;
                    return FALSE;
                },
                reinterpret_cast<LPARAM>(&window)
            );
            if (RECT rc; window && GetClientRect(window, &rc)) {
                int less = --gNudgeWindow; // 1: one pixel narrower, 0: the real size again
                PostMessageW(window, WM_SIZE, IsZoomed(window) ? SIZE_MAXIMIZED : SIZE_RESTORED,
                             MAKELPARAM(rc.right - rc.left - less, rc.bottom - rc.top));
            } else gNudgeWindow = 0;
        }
        for (int i = 0; i < 4; ++i) gGuiBySub[i] = nullptr;
        for (auto& [sub, c] : client->getMinecraftGame().getClientInstanceMap())
            if (c && int(sub) >= 0 && int(sub) < 4) gGuiBySub[int(sub)] = c->getGuiData().get(), gClientBySub[int(sub)] = c.get();
        {
            int present = 0;
            for (int i = 0; i < 4; ++i) present |= gGuiBySub[i].load() ? 1 << i : 0;
            if (gPresent.exchange(present) != present) gResize = true; // everyone's part is worked out again
        }
        // when the number of players changes, every player's interface size is worked out again: with three players
        // player 1 keeps the same half as with two, so the game would not recalculate it (see GuiScaleHook)
        if (static int lastCount = 0; gSplitCount != lastCount || gResize.exchange(false)) {
            lastCount = gSplitCount;
            // 65AAA00 (client, whole screen, safe zone): the game's own per-player sizing (part of the screen, interface
            // size, screen size data, viewport), found with Ghidra; called by the game only on some changes
            if (gLastScreen.x > 0)
                for (auto& [sub, c] : client->getMinecraftGame().getClientInstanceMap())
                    if (c) reinterpret_cast<void (*)(void*, Vec2 const*, Vec2 const*)>(gameBase() + 0x65AAA00)(c.get(), &gLastScreen, &gLastSafe);
            // the interface keeps its old size until the window changes size: tell the window it did (1 px less, then
            // back), as a resize by hand does (shortcut: a window message, not the game's own resize path)
            gNudgeWindow = 2;
            note("gui: {} players, sizes worked out again", int(lastCount));
        }
        // research "ssd3 N": player N's stored part size (px and interface units) halved along player 1's full side
        if (int who = gSsd3; who && gSplitCount == 3 && gLayout3)
            for (auto& [sub, c] : client->getMinecraftGame().getClientInstanceMap())
                if (c && int(sub) == who - 1)
                    if (auto gui = c->getGuiData().get(); gui && !gSsdDone) {
                        auto d = reinterpret_cast<float*>(&gui->mScreenSizeData);
                        int  k = gDirection == 1 ? 1 : 0;
                        d[2 + k] *= 0.5f, d[4 + k] *= 0.5f;
                        gSsdDone = true;
                        note("ssd3: player {} sizes now {} {} {} {}", who, d[2], d[3], d[4], d[5]);
                    }
        { // research: each player's interface size and HUD size, logged when they change
            static std::string last;
            std::string        now;
            for (auto& [sub, c] : client->getMinecraftGame().getClientInstanceMap())
                if (c)
                    if (auto gui = c->getGuiData().get()) {
                        auto n = c->getNormalizedViewportSize();
                        auto d = reinterpret_cast<float const*>(&gui->mScreenSizeData);
                        now += fmt::format(" p{} scale {} norm {:.2f}x{:.2f} sizes {} {} {} {} {} {};", int(sub) + 1, float(gui->mGuiScale), n.x, n.y,
                                           d[0], d[1], d[2], d[3], d[4], d[5]);
                    }
            if (now != last) note("gui:{}", last = now);
        }
        // the game's interface size over the whole window (player 1 alone), for the menus: split screen shrinks each player's
        if (auto map = client->getMinecraftGame().getClientInstanceMap(); map.size() == 1 && map.begin()->second)
            if (auto gui = map.begin()->second->getGuiData().get(); gui && float(gui->mGuiScale) > 0) gWholeGuiScale = gui->mGuiScale;
        // a controller whose player is in the world is not joining any more (Start asks again once it is free)
        for (auto& [sub, c] : client->getMinecraftGame().getClientInstanceMap())
            if (c && !gJoiningPad.empty()) gJoiningPad.erase(padOfController(c->getControllerId()));
    }
    auto path = MyMod::getInstance().getSelf().getModDir() / "trigger.txt";
    if (std::filesystem::exists(path)) {
        std::vector<std::pair<std::string, int>> cmds;
        {
            std::ifstream in(path);
            for (std::string line; std::getline(in, line);) {
                std::istringstream words(line);
                std::string        cmd;
                int                arg = 0;
                if (words >> cmd) {
                    if (std::string word; words >> word) try { arg = std::stoi(word, nullptr, 0); } catch (...) {} // 0x... for hex
                    cmds.emplace_back(cmd, arg);
                }
            }
        }
        std::error_code ec;
        std::filesystem::remove(path, ec);
        for (auto& [cmd, arg] : cmds) runTrigger(cmd, arg);
    }
    ll::thread::ClientThreadExecutor::getDefault().executeAfter(pollTrigger, std::chrono::milliseconds(50));
}

MyMod& MyMod::getInstance() {
    static MyMod instance;
    return instance;
}

static std::atomic_bool      gPlatformHooked = false;
static auto fn(auto f) { return reinterpret_cast<ll::memory::FuncPtr>(f); }

// ---- Choosing the Xbox account ----
// At start the game signs in the account of the Windows Xbox app: XUserAddAsync(options 1, "add the default user
// silently"). With "askAccount": true in config.json the game asks with options 0 instead, and Windows shows its own
// Xbox sign-in window ("Sign in with a different account"). Every game instance (every mods folder) has its own
// config.json, so each can use its own account.
// The Game Runtime has no exports: its functions are small wrappers in the game's exe that ask one interface for a
// virtual function. XUserAddAsync is the wrapper that asks interface 01acd177-91f9-4763-a38e-ccbb55ce32e0 for the
// function at +0x38 (found by that, as the addresses change with every game version).
namespace account {
static ll::memory::FuncPtr gAddAsync = nullptr;

static bool configFlag(char const* name) {
    std::ifstream in(MyMod::getInstance().getSelf().getModDir() / "config.json");
    std::string   text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    auto          at = text.find(std::string("\"") + name + "\"");
    if (at == std::string::npos) return false;
    auto colon = text.find(':', at);
    if (colon == std::string::npos) return false;
    auto value = text.find_first_not_of(" \t\r\n", colon + 1);
    return value != std::string::npos && text.compare(value, 4, "true") == 0;
}
static int configInt(char const* name, int otherwise) {
    std::ifstream in(MyMod::getInstance().getSelf().getModDir() / "config.json");
    std::string   text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    auto          at = text.find(std::string("\"") + name + "\"");
    if (at == std::string::npos) return otherwise;
    auto colon = text.find(':', at);
    return colon == std::string::npos ? otherwise : std::atoi(text.c_str() + colon + 1);
}
// writes "name": value into config.json, keeping the rest of the file as it is
static void setConfigInt(char const* name, int value) {
    auto        file = MyMod::getInstance().getSelf().getModDir() / "config.json";
    std::string text;
    {
        std::ifstream in(file);
        text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    auto key = std::string("\"") + name + "\"";
    if (auto at = text.find(key); at != std::string::npos) {
        auto from = text.find(':', at) + 1, to = text.find_first_of(",}\r\n", from);
        text.replace(from, to - from, fmt::format(" {}", value));
    } else if (auto end = text.rfind('}'); end != std::string::npos) {
        auto last = text.find_last_not_of(" \t\r\n", end - 1); // the end of the last value, or the '{'
        bool empty = last == std::string::npos || text[last] == '{';
        text.insert(empty ? end : last + 1, fmt::format(fmt::runtime(empty ? "  {}: {}\n" : ",\n  {}: {}"), key, value));
    } else text = fmt::format("{{\n  {}: {}\n}}\n", key, value);
    std::ofstream(file, std::ios::trunc) << text;
}

// The game's own sign-in at start is XUserAddAsync(1) (three times). "askAccount" shows the picker for those; any
// later call (the game signing in again after "Sign out" in the settings) shows it always.
static bool             gAsk = false;
static std::atomic<int> gAddCalls{0};
// "ownAccount" without a signed-in account: the game starts signed out (its start-up sign-ins fail at once, as if the
// account window was cancelled), and its Sign in button (a later XUserAddAsync) opens the sign-in window of the mod;
// the game's request then completes with the real user, whose id and tokens are the own account's.
static std::atomic<bool> gNeedLogin{false};
namespace own {
static void login(std::function<void(bool)> done);
extern std::mutex                gCancelLock;
extern std::set<uint64_t>        gCancel;
extern std::atomic<bool>         gActive;
} // namespace own
static constexpr uint64_t kCancelled = 0x89245550; // E_GAMEUSER_NO_DEFAULT_USER: no one is signed in on this PC (the game then offers Sign in)
static long addAsyncDetour(int options, void* block) {
    int  call   = ++gAddCalls;
    if (gNeedLogin) {
        auto start = reinterpret_cast<long (*)(int, void*)>(gAddAsync);
        if (call <= 3) { // the game's own automatic start-up calls, not a button press
            if (own::gActive) {
                note("account: XUserAddAsync(options {}) call {}: already signed in with the own account", options, call);
                return start(1, block);
            }
            note("account: XUserAddAsync(options {}) call {}: signed out until the own account signs in", options, call);
            {
                std::lock_guard lock(own::gCancelLock);
                own::gCancel.insert(reinterpret_cast<uint64_t>(block));
            }
            return start(1, block); // the request completes normally; addResult then answers "cancelled"
        }
        // a later call is a Sign in button press (main menu, or Settings > Account after Sign out): always offer the
        // mod's own sign-in window, even when an own account is already active, so a different one can be chosen.
        note("account: XUserAddAsync(options {}) call {}: the Sign in button: opening the sign-in window", options, call);
        own::login([block, start](bool ok) {
            if (!ok) {
                std::lock_guard lock(own::gCancelLock);
                own::gCancel.insert(reinterpret_cast<uint64_t>(block));
            }
            start(1, block); // completes the game's request: with the user, or (cancelled) with the error from addResult
        });
        return 0;
    }
    bool picker = options == 1 && (gAsk || call > 3);
    note("account: XUserAddAsync(options {}) call {}{}", options, call, picker ? ": asking for the account picker instead" : "");
    return reinterpret_cast<long (*)(int, void*)>(gAddAsync)(picker ? 0 : options, block);
}

// The wrapper that asks the interface `guid` for its virtual function at `slot`, or 0 (none, or several).
static std::vector<uintptr_t> findWrappers(uint8_t const (&guid)[16], uint16_t slot) {
    auto [rdata, rdataEnd] = imageSection(".rdata");
    auto [text, textEnd]   = imageSection(".text");
    if (!rdata || !text) return {};
    std::set<uintptr_t> guids;
    for (auto* at = reinterpret_cast<uint8_t const*>(rdata); at < reinterpret_cast<uint8_t const*>(rdataEnd);) {
        at = std::search(at, reinterpret_cast<uint8_t const*>(rdataEnd), std::begin(guid), std::end(guid));
        if (at >= reinterpret_cast<uint8_t const*>(rdataEnd)) break;
        guids.insert(reinterpret_cast<uintptr_t>(at));
        at += 16;
    }
    std::vector<uintptr_t> all;
    auto*                  code = reinterpret_cast<uint8_t const*>(text);
    for (size_t i = 0; text + i + 7 <= textEnd; ++i) {
        if ((code[i] & 0xFB) != 0x48 || code[i + 1] != 0x8D || (code[i + 2] & 0xC7) != 0x05) continue; // lea r64, [rip+disp]
        if (!guids.contains(text + i + 7 + *reinterpret_cast<int32_t const*>(code + i + 3))) continue;
        uintptr_t begin = 0;
        auto      fn    = functionAt(text + i, begin);
        if (!fn || std::find(all.begin(), all.end(), begin) != all.end()) continue;
        size_t size = fn->EndAddress - fn->BeginAddress;
        if (size > 0x100) continue;
        auto* body   = reinterpret_cast<uint8_t const*>(begin);
        bool  slot38 = false; // mov rax, [rax+0x38]
        for (size_t k = 0; k + 4 <= size; ++k) slot38 |= body[k] == 0x48 && body[k + 1] == 0x8B && ((body[k + 2] == 0x40 && body[k + 3] == slot) ||
                                                                (slot >= 0x80 && k + 7 <= size && body[k + 2] == 0x80 && body[k + 3] == (slot & 0xFF) && body[k + 4] == (slot >> 8)));
        if (!slot38) continue;
        all.push_back(begin);
    }
    return all;
}
static uintptr_t findWrapper(uint8_t const (&guid)[16], uint16_t slot) {
    auto all = findWrappers(guid, slot);
    return all.size() == 1 ? all[0] : 0;
}

static constexpr uint8_t kUserGuid[16]  = {0x77, 0xD1, 0xAC, 0x01, 0xF9, 0x91, 0x63, 0x47, 0xA3, 0x8E, 0xCC, 0xBB, 0x55, 0xCE, 0x32, 0xE0};
static constexpr uint8_t kAsyncGuid[16] = {0xCB, 0x7D, 0x3B, 0x07, 0xCF, 0x1F, 0x30, 0x40, 0x94, 0xBE, 0xE3, 0xC9, 0xEB, 0x62, 0x34, 0x28};
static uintptr_t findAddAsync() { return findWrapper(kUserGuid, 0x38); }

// Signs in another account: the Windows account picker, then the user. `done` runs on that worker thread.
// XUserAddAsync(options, XAsyncBlock*), XAsyncGetStatus(block, wait) and XUserAddResult(block, XUserHandle*) are the
// wrappers of the interfaces at slots +0x38 / +0x18 / +0x40.
static std::atomic<void*> gSecondUser{nullptr};
static void signIn(std::function<void(void*)> done) {
    std::thread([done = std::move(done)] {
        auto add    = reinterpret_cast<long (*)(int, void*)>(gAddAsync ? gAddAsync : reinterpret_cast<ll::memory::FuncPtr>(findWrapper(kUserGuid, 0x38)));
        auto status = reinterpret_cast<long (*)(void*, int)>(findWrapper(kAsyncGuid, 0x18));
        auto result = reinterpret_cast<long (*)(void*, void**)>(findWrapper(kUserGuid, 0x40));
        note("account: sign-in wrappers: add {} status {} result {}", reinterpret_cast<void*>(add), reinterpret_cast<void*>(status),
             reinterpret_cast<void*>(result));
        if (!add || !status || !result) return done(nullptr);
        alignas(16) unsigned char block[64] = {}; // XAsyncBlock
        long hr = add(0, block);
        note("account: XUserAddAsync(0) for another account: 0x{:X}", unsigned(hr));
        if (hr < 0) return done(nullptr);
        hr = status(block, 1);
        void* user = nullptr;
        long  got  = hr >= 0 ? result(block, &user) : hr;
        note("account: the sign-in finished: status 0x{:X}, result 0x{:X}, user {}", unsigned(hr), unsigned(got), user);
        done(got >= 0 ? user : nullptr);
    }).detach();
}

// The Account page of the settings skips its "Sign out of your Microsoft account" row on Windows: a virtual call on the
// game object (slot 0x2b0) answers false and the code jumps over the row. The jump is removed so the row is shown:
//   mov rax,[r13]; mov rax,[rax+0x2b0]; mov rcx,r13; call [..]; nop; mov rsi,[rbp+0x380]; test al,al; jz skip
static void showSignOutRow() {
    static constexpr int16_t pat[] = {0x49, 0x8B, 0x45, 0x00, 0x48, 0x8B, 0x80, 0xB0, 0x02, 0x00, 0x00, 0x4C, 0x89, 0xE9, 0xFF, 0x15,
                                      -1,   -1,   -1,   -1,   0x90, 0x48, 0x8B, 0xB5, -1,   -1,   0x00, 0x00, 0x84, 0xC0, 0x0F, 0x84};
    constexpr size_t n = sizeof(pat) / sizeof(pat[0]);
    auto [text, end]   = imageSection(".text");
    auto* code         = reinterpret_cast<uint8_t*>(text);
    uint8_t* found     = nullptr;
    int      hits      = 0;
    for (size_t i = 0; text && i + n + 4 <= size_t(end - text); ++i) {
        size_t k = 0;
        while (k < n && (pat[k] < 0 || code[i + k] == pat[k])) ++k;
        if (k == n) found = code + i + n - 2, ++hits;
    }
    if (hits != 1) return note("account: the sign-out row's condition was not found ({} matches)", hits);
    DWORD old;
    if (!VirtualProtect(found, 6, PAGE_EXECUTE_READWRITE, &old)) return note("account: could not patch the sign-out row");
    static constexpr uint8_t nop6[6] = {0x66, 0x0F, 0x1F, 0x44, 0x00, 0x00};
    std::memcpy(found, nop6, 6);
    VirtualProtect(found, 6, old, &old);
    note("account: Settings > Account shows the sign-out row (patched rva {:X})", reinterpret_cast<uintptr_t>(found) - gameBase());
}

// ---- Own account: a Microsoft account signed in through the browser, not tied to the Xbox app ----
// The Game Runtime's sign-in is shared by the whole PC (the Xbox app's account), so every instance would have the same
// account. With "ownAccount" in config.json the game gets a stand-in user instead: its Xbox id comes from the account that
// was signed in with a code at microsoft.com/link (saved in account.json next to the mod), and the Xbox tokens the game
// asks for (PlayFab, Realms, Xbox Live...) are made from that account. The game's user handle stays the real one (the
// Xbox services library uses it inside the runtime) but the Xbox id and the tokens it gets are the own account's.
namespace own {
static constexpr char const* kClient = "0000000048183522"; // the public client id of Minecraft for Android (Bedrock)
static std::mutex            gLock;
static std::string           gRefresh, gGamertag, gUserToken;
static uint64_t              gXuid       = 0;
static int64_t               gUserTokenAt = 0;
struct Cached {
    std::string header;
    int64_t     at = 0;
};
static std::map<std::string, Cached> gXsts;
std::atomic<bool>                    gActive{false}; // forward-declared above addAsyncDetour, outside this namespace's second opening
std::mutex                           gCancelLock;
std::set<uint64_t>                   gCancel;

static int64_t nowSeconds() { return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }

static std::string jstr(std::string const& text, char const* key) { // the first "key":"value" string
    auto at = text.find(std::string("\"") + key + "\"");
    if (at == std::string::npos) return {};
    at = text.find(':', at);
    if (at == std::string::npos) return {};
    at = text.find_first_not_of(" \t\r\n", at + 1);
    if (at == std::string::npos || text[at] != '"') return {};
    std::string out;
    for (size_t i = at + 1; i < text.size() && text[i] != '"'; ++i) {
        if (text[i] == '\\' && i + 1 < text.size()) ++i;
        out += text[i];
    }
    return out;
}

static std::string urlEncode(std::string const& in) {
    std::string out;
    for (unsigned char c : in) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += char(c);
        else out += fmt::format("%{:02X}", c);
    }
    return out;
}

static std::string urlDecode(std::string const& in) {
    std::string out;
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            out += char(std::strtol(in.substr(i + 1, 2).c_str(), nullptr, 16));
            i += 2;
        } else out += in[i];
    }
    return out;
}

// One HTTPS POST. Returns the status (0 when the request failed) and the body.
static std::pair<int, std::string> post(std::wstring const& host, std::wstring const& path, std::string const& body, bool json,
                                        std::wstring const& extraHeaders = L"", wchar_t const* verb = L"POST") {
    std::pair<int, std::string> result{0, {}};
    HINTERNET                   session = WinHttpOpen(L"SplitScreenMod", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0);
    if (!session) return result;
    if (HINTERNET connection = WinHttpConnect(session, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0)) {
        if (HINTERNET request = WinHttpOpenRequest(connection, verb, path.c_str(), nullptr, nullptr, nullptr, WINHTTP_FLAG_SECURE)) {
            std::wstring headers = json ? L"Content-Type: application/json\r\nAccept: application/json\r\nx-xbl-contract-version: 1"
                                        : L"Content-Type: application/x-www-form-urlencoded";
            if (!extraHeaders.empty()) headers += L"\r\n" + extraHeaders;
            if (WinHttpSendRequest(request, headers.c_str(), DWORD(-1), const_cast<char*>(body.data()), DWORD(body.size()), DWORD(body.size()), 0)
                && WinHttpReceiveResponse(request, nullptr)) {
                DWORD status = 0, size = sizeof status;
                WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &size, nullptr);
                result.first = int(status);
                for (DWORD got = 0; WinHttpQueryDataAvailable(request, &got) && got;) {
                    std::string chunk(got, '\0');
                    DWORD       read = 0;
                    if (!WinHttpReadData(request, chunk.data(), got, &read)) break;
                    result.second.append(chunk, 0, read);
                }
            }
            WinHttpCloseHandle(request);
        }
        WinHttpCloseHandle(connection);
    }
    WinHttpCloseHandle(session);
    return result;
}

static std::filesystem::path accountFile() { return MyMod::getInstance().getSelf().getModDir() / "account.json"; }

static void save() {
    std::ofstream(accountFile()) << fmt::format("{{\n  \"refreshToken\": \"{}\",\n  \"xuid\": \"{}\",\n  \"gamertag\": \"{}\"\n}}\n", gRefresh, gXuid, gGamertag);
}

static void load() {
    std::ifstream in(accountFile());
    std::string   text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    gRefresh  = jstr(text, "refreshToken");
    gGamertag = jstr(text, "gamertag");
    auto xuid = jstr(text, "xuid");
    gXuid     = xuid.empty() ? 0 : std::strtoull(xuid.c_str(), nullptr, 10);
}

// The Xbox Live user token (from the OAuth access token, which the refresh token renews).
static bool userToken() { // gLock held
    if (!gUserToken.empty() && nowSeconds() - gUserTokenAt < 6 * 3600) return true;
    if (gRefresh.empty()) return false;
    auto [status, body] = post(L"login.live.com", L"/oauth20_token.srf",
                               fmt::format("client_id={}&grant_type=refresh_token&scope={}&refresh_token={}", kClient,
                                           urlEncode("service::user.auth.xboxlive.com::MBI_SSL"), urlEncode(gRefresh)),
                               false);
    auto access = jstr(body, "access_token");
    if (status != 200 || access.empty()) return note("account: renewing the sign-in failed (HTTP {})", status), false;
    if (auto renewed = jstr(body, "refresh_token"); !renewed.empty() && renewed != gRefresh) gRefresh = renewed, save();
    std::tie(status, body) = post(L"user.auth.xboxlive.com", L"/user/authenticate",
                                  fmt::format("{{\"Properties\":{{\"AuthMethod\":\"RPS\",\"SiteName\":\"user.auth.xboxlive.com\",\"RpsTicket\":\"t={}\"}},"
                                              "\"RelyingParty\":\"http://auth.xboxlive.com\",\"TokenType\":\"JWT\"}}",
                                              access),
                                  true);
    gUserToken = status == 200 ? jstr(body, "Token") : std::string{};
    if (gUserToken.empty()) return note("account: the Xbox Live user token failed (HTTP {})", status), false;
    gUserTokenAt = nowSeconds();
    return true;
}

// The "XBL3.0 x=<hash>;<token>" header for a relying party; empty when it could not be made.
static std::string xsts(std::string const& relyingParty, bool identity = false) {
    std::lock_guard lock(gLock);
    auto            found = gXsts.find(relyingParty);
    if (found != gXsts.end() && nowSeconds() - found->second.at < 4 * 3600) return found->second.header;
    if (!userToken()) return {};
    auto [status, body] = post(L"xsts.auth.xboxlive.com", L"/xsts/authorize",
                               fmt::format("{{\"Properties\":{{\"SandboxId\":\"RETAIL\",\"UserTokens\":[\"{}\"]}},\"RelyingParty\":\"{}\",\"TokenType\":\"JWT\"}}",
                                           gUserToken, relyingParty),
                               true);
    auto token = jstr(body, "Token"), hash = jstr(body, "uhs");
    if (status != 200 || token.empty() || hash.empty()) return note("account: the Xbox token for {} failed (HTTP {})", relyingParty, status), std::string{};
    if (identity) {
        auto id = jstr(body, "xid"), tag = jstr(body, "gtg");
        if (!id.empty()) gXuid = std::strtoull(id.c_str(), nullptr, 10);
        if (!tag.empty()) gGamertag = tag;
    }
    auto header                = "XBL3.0 x=" + hash + ";" + token;
    gXsts[relyingParty]        = {header, nowSeconds()};
    return header;
}

// The relying party the game's token request for `url` needs.
static std::string relyingParty(std::string_view url) {
    auto scheme = url.find("://");
    if (scheme == std::string_view::npos) return "http://xboxlive.com";
    auto host = url.substr(scheme + 3);
    host      = host.substr(0, host.find_first_of("/:?"));
    auto ends = [&](std::string_view tail) { return host.size() >= tail.size() && host.substr(host.size() - tail.size()) == tail; };
    if (host == "xboxlive.com" || ends(".xboxlive.com")) return "http://xboxlive.com";
    if (ends("playfabapi.com")) return "rp://playfabapi.com/";
    return std::string(url.substr(0, scheme)) + "://" + std::string(host) + "/";
}

static void findOwnLocalId();
static void announceChange();
static std::atomic<bool> gLoginOk{false};
// The sign-in worked: keeps the account and shows which one it is.
static bool finishLogin(std::string const& refresh) {
    {
        std::lock_guard lock(gLock);
        gRefresh = refresh;
        gUserToken.clear();
        gXsts.clear();
    }
    if (xsts("http://xboxlive.com", true).empty()) return false;
    {
        std::lock_guard lock(gLock);
        save();
    }
    gActive  = true; // gNeedLogin stays true: it now means "ownAccount mode", so a later Sign out/Sign in never hits the real picker
    gLoginOk = true;
    note("account: signed in as {} (xuid {})", gGamertag, gXuid);
    findOwnLocalId();
    announceChange();
    return true;
}

// ---- Sign-in in a window of the game: Microsoft's page in WebView2; its redirect to oauth20_desktop.srf carries the code ----
// (Microsoft only accepts that address for this client, so an outside browser cannot hand the code back.)
static constexpr wchar_t const* kRedirect = L"https://login.live.com/oauth20_desktop.srf";

template <class Interface, class... Args> struct Handler : Interface {
    std::function<HRESULT(Args...)> fn;
    std::atomic<ULONG>              refs{1};
    explicit Handler(std::function<HRESULT(Args...)> f) : fn(std::move(f)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        if (id == __uuidof(Interface) || id == __uuidof(IUnknown)) {
            *out = this;
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    ULONG STDMETHODCALLTYPE Release() override {
        auto left = --refs;
        if (!left) delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE Invoke(Args... args) override { return fn(args...); }
};
template <class Interface, class... Args, class F> static Interface* handler(F fn) { return new Handler<Interface, Args...>(std::function<HRESULT(Args...)>(std::move(fn))); }

static std::wstring gWebCode;
static HWND         gWebWindow = nullptr;
static ICoreWebView2Controller* gWebController = nullptr;

static LRESULT CALLBACK webProc(HWND window, UINT message, WPARAM w, LPARAM l) {
    if (message == WM_SIZE && gWebController) {
        RECT bounds;
        GetClientRect(window, &bounds);
        gWebController->put_Bounds(bounds);
    }
    if (message == WM_DESTROY) PostQuitMessage(0);
    return DefWindowProcW(window, message, w, l);
}

// Returns the authorization code ("" when the window was closed, failed or WebView2 is missing); `available` tells if WebView2 started.
static std::string webCode(bool& available, wchar_t const* prompt = L"login") {
    available = false;
    HMODULE loader = LoadLibraryW(L"WebView2Loader.dll");
    auto    create = loader ? reinterpret_cast<decltype(&CreateCoreWebView2EnvironmentWithOptions)>(GetProcAddress(loader, "CreateCoreWebView2EnvironmentWithOptions")) : nullptr;
    if (!create) return {};
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    WNDCLASSW cls{};
    cls.lpfnWndProc   = webProc;
    cls.hInstance     = GetModuleHandleW(nullptr);
    cls.lpszClassName = L"SplitScreenModSignIn";
    cls.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&cls);
    gWebWindow = CreateWindowW(cls.lpszClassName, L"Sign in to Minecraft", WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT, 520, 720, nullptr, nullptr,
                               cls.hInstance, nullptr);
    gWebCode.clear();
    auto folder = (MyMod::getInstance().getSelf().getModDir() / "webview").wstring();
    std::wstring url = L"https://login.live.com/oauth20_authorize.srf?client_id=0000000048183522&response_type=code&prompt=" + std::wstring(prompt) +
                       L""
                       L"&scope=service::user.auth.xboxlive.com::MBI_SSL&redirect_uri=https%3A%2F%2Flogin.live.com%2Foauth20_desktop.srf";
    bool started = false;
    HRESULT hr = create(nullptr, folder.c_str(), nullptr,
        handler<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler, HRESULT, ICoreWebView2Environment*>([&, url](HRESULT result, ICoreWebView2Environment* env) -> HRESULT {
            if (FAILED(result) || !env) return PostMessageW(gWebWindow, WM_CLOSE, 0, 0), S_OK;
            env->CreateCoreWebView2Controller(
                gWebWindow, handler<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler, HRESULT, ICoreWebView2Controller*>([&, url](HRESULT r2, ICoreWebView2Controller* controller) -> HRESULT {
                    if (FAILED(r2) || !controller) return PostMessageW(gWebWindow, WM_CLOSE, 0, 0), S_OK;
                    started        = true;
                    gWebController = controller;
                    controller->AddRef();
                    RECT bounds;
                    GetClientRect(gWebWindow, &bounds);
                    controller->put_Bounds(bounds);
                    ICoreWebView2* web = nullptr;
                    controller->get_CoreWebView2(&web);
                    EventRegistrationToken token;
                    web->add_NavigationStarting(
                        handler<ICoreWebView2NavigationStartingEventHandler, ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs*>([](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
                            LPWSTR raw = nullptr;
                            args->get_Uri(&raw);
                            std::wstring uri = raw ? raw : L"";
                            CoTaskMemFree(raw);
                            if (uri.rfind(kRedirect, 0) == 0) {
                                args->put_Cancel(TRUE);
                                auto at = uri.find(L"code=");
                                if (at != std::wstring::npos) {
                                    auto end = uri.find(L'&', at);
                                    gWebCode = uri.substr(at + 5, end == std::wstring::npos ? end : end - at - 5);
                                }
                                PostMessageW(gWebWindow, WM_CLOSE, 0, 0);
                            }
                            return S_OK;
                        }),
                        &token);
                    web->Navigate(url.c_str());
                    return S_OK;
                }));
            return S_OK;
        }));
    if (FAILED(hr)) {
        DestroyWindow(gWebWindow);
        return {};
    }
    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    available = started;
    if (gWebController) gWebController->Release(), gWebController = nullptr;
    std::string code;
    for (wchar_t c : gWebCode) code += c < 128 ? char(c) : '?';
    return urlDecode(code); // the code in the redirect URL is percent-encoded (e.g. "%3D" for "="); webLogin() re-encodes it to send
}

static bool webLogin() {
    bool  available = false;
    auto  code      = webCode(available);
    if (!available) return false;
    if (code.empty()) return note("account: the sign-in window was closed without signing in"), true;
    auto [status, body] = post(L"login.live.com", L"/oauth20_token.srf",
                               fmt::format("client_id={}&grant_type=authorization_code&code={}&redirect_uri={}&scope={}", kClient, urlEncode(code),
                                           urlEncode("https://login.live.com/oauth20_desktop.srf"), urlEncode("service::user.auth.xboxlive.com::MBI_SSL")),
                               false);
    auto refresh = jstr(body, "refresh_token");
    if (status != 200 || refresh.empty()) return note("account: the sign-in code was refused (HTTP {})", status), true;
    finishLogin(refresh);
    return true;
}

// Fallback without WebView2: a code to enter at microsoft.com/link (copied to the clipboard, the page opens in the browser).
static void deviceLogin() {
    auto [status, body] = post(L"login.live.com", L"/oauth20_connect.srf",
                               fmt::format("client_id={}&scope={}&response_type=device_code", kClient, urlEncode("service::user.auth.xboxlive.com::MBI_SSL")), false);
    auto code = jstr(body, "user_code"), device = jstr(body, "device_code"), page = jstr(body, "verification_uri");
    if (code.empty() || device.empty()) return note("account: could not start the sign-in (HTTP {})", status);
    note("account: sign-in code {} at {}", code, page);
    if (OpenClipboard(nullptr)) {
        EmptyClipboard();
        if (HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, code.size() + 1)) {
            std::memcpy(GlobalLock(mem), code.c_str(), code.size() + 1);
            GlobalUnlock(mem);
            SetClipboardData(CF_TEXT, mem);
        }
        CloseClipboard();
    }
    ShellExecuteA(nullptr, "open", page.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    std::thread([code, page] {
        MessageBoxA(nullptr, fmt::format("Enter the code {} at {} to sign in (the code is in the clipboard).\n\nClose this window when you are done.", code, page).c_str(),
                    "Split screen mod: sign in", MB_OK | MB_TOPMOST | MB_SETFOREGROUND);
    }).detach();
    for (int i = 0; i < 180; ++i) {
        Sleep(5000);
        auto [st, answer] = post(L"login.live.com", L"/oauth20_token.srf",
                                 fmt::format("client_id={}&grant_type=urn:ietf:params:oauth:grant-type:device_code&device_code={}", kClient, urlEncode(device)), false);
        if (auto refresh = jstr(answer, "refresh_token"); st == 200 && !refresh.empty()) {
            finishLogin(refresh);
            break;
        }
        if (auto error = jstr(answer, "error"); !error.empty() && error != "authorization_pending") {
            note("account: the sign-in failed: {}", error);
            break;
        }
    }
}

// Signs the account in: a Microsoft sign-in window of the game (or, without WebView2, a code at microsoft.com/link).
static void login(std::function<void(bool)> done) {
    static std::atomic<bool> running{false};
    if (running.exchange(true)) return;
    std::thread([done = std::move(done)] {
        gLoginOk = false;
        if (!webLogin()) deviceLogin();
        running = false;
        if (done) done(gLoginOk);
    }).detach();
}

// A lighter sign-in, through the mod's own browser window, for ANOTHER split-screen player's own account (see
// signInController, outside this namespace): nothing here is kept or shared with the main account above. `done` gets
// the account's xuid, gamertag and XBL user token (empty gamertag on failure or cancel).
// The XBL user token, xuid and gamertag of a Microsoft access token (the end of every slot sign-in).
static void slotIdentity(std::string const& access, uint64_t& xuid, std::string& gamertag, std::string& userToken) {
    auto [status, body] = post(L"user.auth.xboxlive.com", L"/user/authenticate",
                               fmt::format("{{\"Properties\":{{\"AuthMethod\":\"RPS\",\"SiteName\":\"user.auth.xboxlive.com\","
                                           "\"RpsTicket\":\"t={}\"}},\"RelyingParty\":\"http://auth.xboxlive.com\",\"TokenType\":\"JWT\"}}",
                                           access),
                               true);
    userToken = status == 200 ? jstr(body, "Token") : std::string{};
    if (userToken.empty()) return note("account: the Xbox Live user token failed (HTTP {})", status);
    std::tie(status, body) = post(L"xsts.auth.xboxlive.com", L"/xsts/authorize",
                                  fmt::format("{{\"Properties\":{{\"SandboxId\":\"RETAIL\",\"UserTokens\":[\"{}\"]}},"
                                              "\"RelyingParty\":\"http://xboxlive.com\",\"TokenType\":\"JWT\"}}",
                                              userToken),
                                  true);
    if (status == 200) {
        gamertag = jstr(body, "gtg");
        auto xid = jstr(body, "xid");
        xuid     = xid.empty() ? 0 : std::strtoull(xid.c_str(), nullptr, 10);
    }
    if (gamertag.empty()) note("account: the Xbox gamertag lookup failed (HTTP {})", status);
}

// Split-screen players' accounts, kept like the accounts of a console: players.txt next to the mod, one per line
// (xuid, gamertag, refresh token, tab separated). The file holds sign-in tokens: it must not be shared.
struct SavedSlot {
    uint64_t    xuid = 0;
    std::string gamertag, refresh;
};
static std::mutex gSavedLock;
static std::filesystem::path savedFile() { return MyMod::getInstance().getSelf().getModDir() / "players.txt"; }
static std::vector<SavedSlot> savedSlots() {
    std::lock_guard        lock(gSavedLock);
    std::vector<SavedSlot> out;
    std::ifstream          in(savedFile());
    for (std::string line; std::getline(in, line);) {
        auto a = line.find('\t'), b = a == std::string::npos ? a : line.find('\t', a + 1);
        if (b == std::string::npos) continue;
        out.push_back({std::strtoull(line.substr(0, a).c_str(), nullptr, 10), line.substr(a + 1, b - a - 1), line.substr(b + 1)});
    }
    return out;
}
std::pair<uint64_t, std::string> savedAccount(int index) {
    auto all = savedSlots();
    if (index < 0 || index >= int(all.size())) return {0, {}};
    return {all[index].xuid, all[index].gamertag};
}
static void saveSlot(SavedSlot const& slot) {
    auto all = savedSlots();
    std::erase_if(all, [&](SavedSlot const& s) { return s.xuid == slot.xuid; });
    all.insert(all.begin(), slot); // the latest first
    std::lock_guard lock(gSavedLock);
    std::ofstream   out(savedFile(), std::ios::trunc);
    for (auto& s : all) out << s.xuid << '\t' << s.gamertag << '\t' << s.refresh << '\n';
}
// A saved account signed in again from its refresh token (no window). `done` as signInForSlot's.
static void signInSaved(SavedSlot saved, std::function<void(uint64_t xuid, std::string gamertag, std::string userToken)> done) {
    std::thread([saved, done = std::move(done)]() mutable {
        auto [status, body] = post(L"login.live.com", L"/oauth20_token.srf",
                                   fmt::format("client_id={}&grant_type=refresh_token&scope={}&refresh_token={}", kClient,
                                               urlEncode("service::user.auth.xboxlive.com::MBI_SSL"), urlEncode(saved.refresh)),
                                   false);
        auto        access = jstr(body, "access_token");
        uint64_t    xuid   = 0;
        std::string gamertag, userToken;
        if (status != 200 || access.empty()) note("account: {} could not sign in again (HTTP {}): sign in with the window", saved.gamertag, status);
        else {
            if (auto renewed = jstr(body, "refresh_token"); !renewed.empty()) saved.refresh = renewed;
            slotIdentity(access, xuid, gamertag, userToken);
            if (!gamertag.empty()) saveSlot({xuid, gamertag, saved.refresh});
        }
        if (done) done(xuid, gamertag, userToken);
    }).detach();
}

static void signInForSlot(std::function<void(uint64_t xuid, std::string gamertag, std::string userToken)> done) {
    std::thread([done = std::move(done)] {
        bool        available = false;
        auto        code      = webCode(available, L"select_account"); // a remembered account is one click
        uint64_t    xuid      = 0;
        std::string gamertag, userToken;
        if (!available) note("account: WebView2 is not installed: can't show a sign-in window for this player");
        else if (code.empty()) note("account: the sign-in window was closed without signing in");
        else {
            auto [status, body] = post(L"login.live.com", L"/oauth20_token.srf",
                                       fmt::format("client_id={}&grant_type=authorization_code&code={}&redirect_uri={}&scope={}", kClient,
                                                   urlEncode(code), urlEncode("https://login.live.com/oauth20_desktop.srf"),
                                                   urlEncode("service::user.auth.xboxlive.com::MBI_SSL")),
                                       false);
            auto access = jstr(body, "access_token");
            if (status != 200 || access.empty()) note("account: the sign-in code was refused (HTTP {})", status);
            else {
                slotIdentity(access, xuid, gamertag, userToken);
                if (auto refresh = jstr(body, "refresh_token"); !gamertag.empty() && !refresh.empty()) saveSlot({xuid, gamertag, refresh});
            }
        }
        if (done) done(xuid, gamertag, userToken);
    }).detach();
}

// ---- the hooks ----
using Fn4 = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t);
// A second, third or fourth split-screen player's own Microsoft account, signed in through the mod's own browser
// window like the main account (see signInController() below) - never the Windows account picker, never the Xbox
// app. Its handle is not a real GDK one (GDK only ever hands out one on PC): it is a small distinct stand-in, known
// only to this mod, and every hook below answers its identity and tokens from here directly, never passing it to the
// real implementation (which would not recognise it).
struct SlotAccount {
    uint64_t                                                    xuid = 0;
    std::string                                                 gamertag;
    std::string                                                 userToken; // XBL user token: mints an XSTS token per relying party
    std::mutex                                                  xstsLock;
    std::map<std::string, std::pair<std::string, int64_t>>      xsts; // relyingParty -> {"XBL3.0 x=..." header, fetched at}
    std::string                                                 mcToken; // Minecraft services "MCToken ..." from session/start
    std::string appearance; // its Dressing Room look: the JSON array the persona service calls "universalApp"
    std::string pfid;       // its PlayFab id, lower case (the persona service and repository know accounts by it)
};
static std::mutex  gSessionBodyLock;
static std::string gSessionBody; // the game's own session/start request (its device block and PlayFab ticket)
// Which controller slot a slot account is signed in on: its player enters with the account's own token, also after
// leaving and joining again (as a console keeps a controller's sign-in).
static std::mutex                                     gSlotSubLock;
static std::map<int, std::shared_ptr<SlotAccount>>    gSlotForController;
int slotsPlaying() {
    std::lock_guard lock(gSlotSubLock);
    return int(gSlotForController.size());
}
std::shared_ptr<SlotAccount> accountOfController(int controller) {
    std::lock_guard lock(gSlotSubLock);
    auto            it = gSlotForController.find(controller);
    return it == gSlotForController.end() ? nullptr : it->second;
}
void signOutController(int controller) {
    std::lock_guard lock(gSlotSubLock);
    gSlotForController.erase(controller);
}
bool controllerSignedIn(int controller) {
    std::lock_guard lock(gSlotSubLock);
    return gSlotForController.contains(controller);
}
static std::mutex                            gSlotLock;
static std::map<void*, std::shared_ptr<SlotAccount>> gSlots;
static bool                                  gSlotSafetyReady = false; // every other XUser function is safely covered
static std::atomic<uint64_t>                 gNextSlotHandle{0x5317000000000001ull}; // never a real pointer value in practice
static std::shared_ptr<SlotAccount> slotFor(uint64_t handle) {
    std::lock_guard lock(gSlotLock);
    auto             it = gSlots.find(reinterpret_cast<void*>(handle));
    return it == gSlots.end() ? nullptr : it->second;
}
// Research: which XUser functions the game calls for a slot account (the first few of each).
static void slotUsed(char const* what, std::shared_ptr<SlotAccount> const& slot) {
    static std::mutex                 lock;
    static std::map<std::string, int> counts;
    std::lock_guard                   guard(lock);
    if (++counts[what] <= 3) note("account: the game asks {} for the slot account {}", what, slot->gamertag);
}
// The token for a slot account at a relying party (its own XSTS, from its own XBL user token): never the primary
// account's. Reuses the same HTTP helpers (post/jstr) as the primary account's xsts() below.
static std::string slotXsts(std::shared_ptr<SlotAccount> const& slot, std::string const& relyingParty) {
    {
        std::lock_guard lock(slot->xstsLock);
        if (auto it = slot->xsts.find(relyingParty); it != slot->xsts.end() && nowSeconds() - it->second.second < 4 * 3600) return it->second.first;
    }
    if (slot->userToken.empty()) return {};
    auto [status, body] = post(L"xsts.auth.xboxlive.com", L"/xsts/authorize",
                               fmt::format("{{\"Properties\":{{\"SandboxId\":\"RETAIL\",\"UserTokens\":[\"{}\"]}},\"RelyingParty\":\"{}\",\"TokenType\":\"JWT\"}}",
                                           slot->userToken, relyingParty),
                               true);
    auto token = jstr(body, "Token"), hash = jstr(body, "uhs");
    if (status != 200 || token.empty() || hash.empty())
        return note("account: the Xbox token for a slot account ({}) failed (HTTP {})", relyingParty, status), std::string{};
    auto header = "XBL3.0 x=" + hash + ";" + token;
    std::lock_guard lock(slot->xstsLock);
    slot->xsts[relyingParty] = {header, nowSeconds()};
    return header;
}
// A slot account's Minecraft services session: PlayFab (title 20CA2) with its own Xbox token, then session/start with
// the same device block the game sent for player 1. Returns the "MCToken ..." authorization, or "" on failure.
static std::string slotMinecraftSession(std::shared_ptr<SlotAccount> const& slot) {
    if (!slot->mcToken.empty()) return slot->mcToken;
    auto xbox = slotXsts(slot, relyingParty("https://20CA2.playfabapi.com/"));
    if (xbox.empty()) return note("account: no PlayFab Xbox token for {}", slot->gamertag), std::string{};
    auto [status, body] = post(L"20CA2.playfabapi.com", L"/Client/LoginWithXbox",
                               fmt::format("{{\"CreateAccount\":true,\"TitleId\":\"20CA2\",\"XboxToken\":\"{}\"}}", xbox), true);
    auto ticket = jstr(body, "SessionTicket");
    auto pfid   = jstr(body, "PlayFabId"); // the persona service knows accounts by it, in lower case
    for (auto& ch : pfid) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    if (status != 200 || ticket.empty()) return note("account: PlayFab sign-in of {} failed (HTTP {})", slot->gamertag, status), std::string{};
    std::string request;
    {
        std::lock_guard lock(gSessionBodyLock);
        request = gSessionBody;
    }
    auto old = jstr(request, "token");
    if (request.empty() || old.empty()) return note("account: the game's own session/start was not seen yet"), std::string{};
    request.replace(request.find(old), old.size(), ticket);
    std::tie(status, body) = post(L"authorization.franchise.minecraft-services.net", L"/api/v1.0/session/start", request, true);
    auto header = jstr(body, "authorizationHeader");
    note("account: Minecraft services session of {}: HTTP {}{}", slot->gamertag, status, header.empty() ? fmt::format(", answer {}", body.substr(0, 300)) : "");
    if (status != 200 || header.empty()) return {};
    slot->mcToken = header;
    slot->pfid    = pfid;
    { // the account's Dressing Room appearance, so its player wears its own skin
        std::wstring auth = L"Authorization: ";
        for (char ch : header) auth += wchar_t(static_cast<unsigned char>(ch));
        auto [st, look] = post(L"persona-secondary.franchise.minecraft-services.net", std::wstring(L"/api/v1.0/appearance/active?ids=") + std::wstring(pfid.begin(), pfid.end()), "", true, auth, L"GET");
        // the "universalApp" array, cut out by bracket depth (no strings inside contain brackets)
        if (auto at = look.find("\"universalApp\":"); st == 200 && at != std::string::npos) {
            auto from = look.find('[', at);
            int  depth = 0;
            for (auto i = from; from != std::string::npos && i < look.size(); ++i) {
                depth += look[i] == '[' ? 1 : look[i] == ']' ? -1 : 0;
                if (depth == 0) {
                    slot->appearance = look.substr(from, i - from + 1);
                    break;
                }
            }
        }
        note("account: appearance of {}: HTTP {}, {} bytes kept", slot->gamertag, st, slot->appearance.size());
    }
    return header;
}
// A multiplayer token of the slot account for the joining player's public key ("cpk" of the token the game made).
static std::string slotMultiplayerToken(std::shared_ptr<SlotAccount> const& slot, std::string const& publicKey) {
    auto session = slotMinecraftSession(slot);
    if (session.empty()) return {};
    std::wstring auth = L"Authorization: ";
    for (char ch : session) auth += wchar_t(static_cast<unsigned char>(ch));
    auto [status, body] = post(L"authorization.franchise.minecraft-services.net", L"/api/v1.0/multiplayer/session/start",
                               fmt::format("{{\"publicKey\":\"{}\"}}", publicKey), true, auth);
    auto token = jstr(body, "signedToken");
    note("account: multiplayer token of {}: HTTP {}{}", slot->gamertag, status, token.empty() ? fmt::format(", answer {}", body.substr(0, 300)) : "");
    return status == 200 ? token : std::string{};
}

static ll::memory::FuncPtr gGetId = nullptr;
// XUserGetId(user, uint64_t* xuid)
static std::atomic<uint64_t> gRealXuid{0};
static std::atomic<void*>    gRealHandle{nullptr}; // the real (non-slot) handle last seen: stands in for a slot account
                                                    // in calls that need a genuine handle to complete safely (tokens)
static uint64_t idDetour(uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    if (auto slot = slotFor(a)) {
        slotUsed("its id", slot);
        if (b) *reinterpret_cast<uint64_t*>(b) = slot->xuid;
        return 0;
    }
    auto hr = reinterpret_cast<Fn4>(gGetId)(a, b, c, d);
    if (!b || int32_t(hr) < 0) return hr;
    gRealHandle = reinterpret_cast<void*>(a);
    if (auto real = *reinterpret_cast<uint64_t*>(b); real != gXuid) gRealXuid = real;
    if (gActive) *reinterpret_cast<uint64_t*>(b) = gXuid;
    return hr;
}
static ll::memory::FuncPtr gGetTag = nullptr;
// XUserGetGamertag(user, kind, bufferSize, buffer, size_t* used): the own gamertag for every kind
static uint64_t gamertagDetour(uint64_t user, uint64_t kind, uint64_t size, uint64_t buffer, uint64_t used) {
    if (auto slot = slotFor(user)) {
        slotUsed("its gamertag", slot);
        if (!buffer || size < 2 || size > 4096) return static_cast<uint64_t>(-1);
        auto length = std::min<size_t>(slot->gamertag.size(), size_t(size) - 1);
        std::memcpy(reinterpret_cast<char*>(buffer), slot->gamertag.data(), length);
        reinterpret_cast<char*>(buffer)[length] = 0;
        if (used) *reinterpret_cast<size_t*>(used) = length + 1;
        return 0;
    }
    auto hr = reinterpret_cast<uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t)>(gGetTag)(user, kind, size, buffer, used);
    static std::atomic<int> seen{0};
    if (++seen <= 6) note("account: gamertag call: kind {} size {} -> 0x{:X}", kind, size, uint32_t(hr));
    if (!gActive || int32_t(hr) < 0 || !buffer || size < 2 || size > 4096 || kind > 3 || gGamertag.empty()) return hr;
    auto length = std::min<size_t>(gGamertag.size(), size_t(size) - 1);
    std::memcpy(reinterpret_cast<char*>(buffer), gGamertag.data(), length);
    reinterpret_cast<char*>(buffer)[length] = 0;
    if (used) *reinterpret_cast<size_t*>(used) = length + 1;
    return hr;
}
// XUserGetLocalId(user, uint64_t* id): LeviLauncher names the signed-in player in the menu from this id (its cache
// Cache/gamertags.json lists id -> gamertag), so the id the cache knows for the own gamertag is given.
static ll::memory::FuncPtr gGetLocalId = nullptr;
static uint64_t            gOwnLocalId = 0;
static void findOwnLocalId() {
    std::filesystem::path cache;
    for (auto dir = std::filesystem::absolute(MyMod::getInstance().getSelf().getModDir()).lexically_normal(); dir.has_parent_path() && dir != dir.root_path(); dir = dir.parent_path()) {
        if (std::filesystem::exists(dir / "Cache" / "gamertags.json")) {
            cache = dir / "Cache" / "gamertags.json";
            break;
        }
        if (dir == dir.parent_path()) break;
    }
    std::ifstream in(cache);
    std::string   text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    auto          at = text.find("\"" + gGamertag + "\"");
    if (at == std::string::npos) return note("account: the launcher cache {} does not know {}", cache.string(), gGamertag);
    auto open = text.rfind('"', text.rfind('"', text.rfind(':', at)  - 1) - 1); // the opening quote of the key
    gOwnLocalId = std::strtoull(text.c_str() + open + 1, nullptr, 10);
    note("account: the launcher knows {} as local id {}", gGamertag, gOwnLocalId);
}
static std::atomic<uint64_t> gRealLocalId{0};
static uint64_t localIdDetour(uint64_t user, uint64_t out, uint64_t c, uint64_t d) {
    if (auto slot = slotFor(user)) { // not meaningful for a slot account: answer with its xuid, never the real function
        slotUsed("its local id", slot);
        if (out) *reinterpret_cast<uint64_t*>(out) = slot->xuid;
        return 0;
    }
    auto hr = reinterpret_cast<Fn4>(gGetLocalId)(user, out, c, d);
    if (out && int32_t(hr) >= 0) {
        if (*reinterpret_cast<uint64_t*>(out) != gOwnLocalId) gRealLocalId = *reinterpret_cast<uint64_t*>(out);
        if (gActive && gOwnLocalId) *reinterpret_cast<uint64_t*>(out) = gOwnLocalId;
    }
    return hr;
}
// XUserRegisterForChangeEvent(queue, context, callback, token*): the game's callbacks are called with "signed in again" and
// "gamertag changed" after the own account is signed in, so the game reads the user again without a restart.
static ll::memory::FuncPtr                           gRegisterOrig = nullptr;
static std::mutex                                    gRegLock;
static std::vector<std::pair<uint64_t, uint64_t>>    gRegistrations; // context, callback
static ll::memory::FuncPtr gAddResultOrig = nullptr;
// XUserAddResult(block, XUserHandle*): a sign-in the player cancelled in the mod's window answers "cancelled".
static uint64_t addResultDetour(uint64_t block, uint64_t out, uint64_t c, uint64_t d) {
    bool cancelled = false;
    {
        std::lock_guard lock(gCancelLock);
        cancelled = gCancel.erase(block) > 0;
    }
    auto hr = reinterpret_cast<Fn4>(gAddResultOrig)(block, out, c, d);
    note("account: XUserAddResult block {:X}: real result 0x{:X}{}", block, uint32_t(hr), cancelled ? ", answered 'no default user'" : "");
    return cancelled ? kCancelled : hr;
}
static uint64_t registerDetour(uint64_t queue, uint64_t context, uint64_t callback, uint64_t token) {
    if (callback) {
        std::lock_guard lock(gRegLock);
        gRegistrations.emplace_back(context, callback);
    }
    return reinterpret_cast<Fn4>(gRegisterOrig)(queue, context, callback, token);
}
static void announceChange() {
    auto local = gOwnLocalId ? gOwnLocalId : gRealLocalId.load();
    std::vector<std::pair<uint64_t, uint64_t>> regs;
    {
        std::lock_guard lock(gRegLock);
        regs = gRegistrations;
    }
    note("account: telling the game the user changed ({} callbacks, local id {})", regs.size(), local);
    ll::thread::ClientThreadExecutor::getDefault().execute([regs, local] {
        for (int event : {0, 3}) // XUserChangeEvent::SignedInAgain, Gamertag
            for (auto [context, callback] : regs) reinterpret_cast<void (*)(void*, uint64_t, int)>(callback)(reinterpret_cast<void*>(context), local, event);
    });
}

// The Xbox services library asks the runtime for the real user's id itself, so its web addresses (xuid(...)) carry the
// real id: libHttpClient's HCHttpCallRequestSetUrl(call, method, url) gets the own id put in.
// The Xbox services run inside the Game Runtime, below libHttpClient's hooks: the own id is put into their web
// requests at the WinHTTP calls (the address and the request body; both ids are 16 digits long).
static ll::memory::FuncPtr gWhConnect = nullptr, gWhOpen = nullptr, gWhSend = nullptr, gWhWrite = nullptr, gWhHeaders = nullptr;
// An account player's Dressing Room profiles: the game asks the persona service for "the signed-in user's" profiles
// (appearance/retrieve, the user known only by the Authorization header), always with player 1's sign-in. When the
// account's player starts loading its profiles (see playFabIdDetour), its own sign-in is lent to the next such request.
// shortcut: matched by time (the next retrieve within 20 s), not by caller; player 1 reloads its profiles only at start.
static std::mutex                            gLendLock;
static std::string                           gLentAuth;
static std::chrono::steady_clock::time_point gLentUntil;
static std::map<void*, std::string>         gLentRequests; // WinHTTP request -> the sign-in it goes with
static std::string                           gDressingOwner; // PlayFab id of the player whose Dressing Room is open
void lendPersonaAuth(std::string const& header) {
    std::lock_guard lock(gLendLock);
    gLentAuth  = header;
    gLentUntil = std::chrono::steady_clock::now() + std::chrono::seconds(20);
}
// The Dressing Room opened last: the game makes its editing copies (profile type 10) for that player's PlayFab id.
// Its saves (PUT /appearance) go with that player's sign-in. shortcut: one Dressing Room at a time.
// The purchases (skins, Character Creator items, emotes, capes) the game unlocks come from one inventory, player 1's,
// read again by EntitlementManager::_refreshInventory (1.26.60 rva 633F8C0: this, Bedrock::Threading::Async<void>* out).
// The inventory itself is fetched once and kept: the entitlement service (1.26.60 rva 632EB20, its vtable +0xB8,
// which runs EntitlementRefresher::refreshEntitlements) fetches again only when its session check (the object at
// +0x230, vtable +0x38, rva 63436E0: bool(this), "the signed-in user changed") says so. While an account player's Dressing Room is open the inventory is read again with that
// account's sign-in (see whOpenDetour), and again as player 1's when it closes.
static ll::memory::FuncPtr gRefreshInventoryOrig = nullptr, gEntRefreshOrig = nullptr, gSessionChangedOrig = nullptr;
static std::atomic<void*>  gEntitlements{nullptr}, gEntService{nullptr};
static std::atomic<bool>   gForceRefetch{false};
// A forced fetch asks for the whole inventory (no version), not the changes since player 1's last one.
std::atomic<bool> gFullFetch{false};
static bool sessionChangedDetour(void* self) {
    if (gForceRefetch.exchange(false)) return true;
    return reinterpret_cast<bool (*)(void*)>(gSessionChangedOrig)(self);
}
static void* refreshInventoryDetour(void* self, void* out) {
    gEntitlements = self;
    return reinterpret_cast<void* (*)(void*, void*)>(gRefreshInventoryOrig)(self, out);
}
static void* entRefreshDetour(void* self, void* out, void* c, void* d, void* e, void* f) {
    static std::atomic<int> seen{0};
    if (++seen <= 5)
        note("purchases: inventory service {} asked (kept result {}) from{}", self, *reinterpret_cast<void**>(uintptr_t(self) + 0x238) != nullptr,
             callers()); // research
    gEntService = self;
    return reinterpret_cast<void* (*)(void*, void*, void*, void*, void*, void*)>(gEntRefreshOrig)(self, out, c, d, e, f);
}
static bool accountPfid(std::string const& pfid) {
    std::lock_guard lock(gSlotSubLock);
    for (auto& [controller, account] : gSlotForController)
        if (account && account->pfid == pfid) return true;
    return false;
}
static void refreshInventory() {
    ll::thread::ClientThreadExecutor::getDefault().execute([] {
        auto self = gEntitlements.load();
        if (!self || !gRefreshInventoryOrig) return note("purchases: can't be read again yet");
        gForceRefetch = true;
        gFullFetch    = true;
        // shortcut: the returned Async<void> (a shared state) is left alive too
        auto out = new std::array<uint64_t, 4>{};
        reinterpret_cast<void* (*)(void*, void*)>(gRefreshInventoryOrig)(self, out->data());
    });
}
void setDressingOwner(std::string const& pfid) {
    bool before, after;
    {
        std::lock_guard lock(gLendLock);
        if (gDressingOwner == pfid) return;
        note("persona: the Dressing Room is now PlayFab id {}'s", pfid.empty() ? "nobody" : pfid);
        before         = !gDressingOwner.empty() && accountPfid(gDressingOwner);
        gDressingOwner = pfid;
        after          = !pfid.empty() && accountPfid(pfid);
    }
    if (before || after) {
        note("purchases: read again as {}", after ? "the account's" : "player 1's");
        refreshInventory();
    }
}
static std::string lentRequest(void* request) {
    std::lock_guard lock(gLendLock);
    auto            it = gLentRequests.find(request);
    return it == gLentRequests.end() ? std::string{} : it->second;
}
// "Authorization: ..." in a header block replaced by the lent one (CRLF separated lines).
static std::wstring withLentAuth(std::wstring headers, std::string const& auth) {
    std::wstring lower = headers;
    for (auto& ch : lower) ch = wchar_t(std::towlower(ch));
    auto at = lower.find(L"authorization:"); // the game writes it in lower case
    if (at == std::wstring::npos || auth.empty()) return headers;
    auto end = headers.find(L"\r\n", at);
    headers.replace(at, (end == std::wstring::npos ? headers.size() : end) - at, L"Authorization: " + std::wstring(auth.begin(), auth.end()));
    return headers;
}
static std::mutex          gHostLock;
static std::map<void*, std::wstring> gHosts;
static std::set<void*>               gAuthRequests;
static void* whConnectDetour(void* session, wchar_t const* server, uint16_t port, uint32_t reserved) {
    void* handle = reinterpret_cast<void* (*)(void*, wchar_t const*, uint16_t, uint32_t)>(gWhConnect)(session, server, port, reserved);
    if (handle && server) {
        std::lock_guard lock(gHostLock);
        gHosts[handle] = server;
    }
    return handle;
}
static void* whOpenDetour(void* connection, wchar_t const* verb, wchar_t const* object, wchar_t const* version, wchar_t const* referrer, wchar_t const** types,
                          uint32_t flags) {
    static std::atomic<int> seen{0};
    std::wstring            path = object ? object : L"";
    auto                    real = gRealXuid.load();
    if (gActive && real && !path.empty()) {
        auto from = std::to_wstring(real), to = std::to_wstring(gXuid);
        for (auto at = path.find(from); at != std::wstring::npos; at = path.find(from, at + to.size())) path.replace(at, from.size(), to);
    }
    std::wstring host;
    {
        std::lock_guard lock(gHostLock);
        if (auto it = gHosts.find(connection); it != gHosts.end()) host = it->second;
    }
    bool auth = host.find(L"authorization") != std::wstring::npos;
    if (++seen <= 150 || auth || host.find(L"persona") != std::wstring::npos) {
        if (host.find(L"xboxlive") != std::wstring::npos || host.find(L"playfab") != std::wstring::npos || host.find(L"realms") != std::wstring::npos
            || host.find(L"minecraft") != std::wstring::npos) {
            std::string line;
            for (wchar_t c : host + L" " + (verb ? verb : L"GET") + L" " + path.substr(0, 90)) line += c < 128 ? char(c) : '?';
            note("account: net {}", line);
        }
    }
    void* request = reinterpret_cast<void* (*)(void*, wchar_t const*, wchar_t const*, wchar_t const*, wchar_t const*, wchar_t const**, uint32_t)>(gWhOpen)(
        connection, verb, path.empty() ? object : path.c_str(), version, referrer, types, flags);
    if (auth && request) {
        std::lock_guard lock(gHostLock);
        gAuthRequests.insert(request);
    }
    if (request) { // WinHTTP hands out the same handle values again: a new request starts with no lent sign-in
        std::lock_guard lock(gLendLock);
        gLentRequests.erase(request);
    }
    std::wstring method = verb ? verb : L"GET";
    if (request && host.find(L"entitlements") != std::wstring::npos
        && (path.find(L"/player/inventory") != std::wstring::npos || path.find(L"/currencies/virtual/balances") != std::wstring::npos)) {
        std::string owner, token;
        {
            std::lock_guard lock(gLendLock);
            owner = gDressingOwner;
        }
        if (!owner.empty()) {
            std::lock_guard lock(gSlotSubLock);
            for (auto& [controller, account] : gSlotForController)
                if (account && account->pfid == owner) token = account->mcToken;
        }
        if (!token.empty()) {
            std::lock_guard lock(gLendLock);
            gLentRequests[request] = token;
            note("persona: the purchases request {} goes with the account's sign-in", path.find(L"inventory") != std::wstring::npos ? "inventory" : "Minecoins");
        }
    }
    if (request && host.find(L"persona") != std::wstring::npos && path.find(L"/appearance") != std::wstring::npos
        && path.find(L"/appearance/active") == std::wstring::npos) { // the own profiles: read (retrieve) or saved
        std::string owner;
        {
            std::lock_guard lock(gLendLock);
            owner = gDressingOwner;
        }
        std::string token;
        if (method != L"GET" && !owner.empty()) {
            std::lock_guard lock(gSlotSubLock);
            for (auto& [controller, account] : gSlotForController)
                if (account && account->pfid == owner) token = account->mcToken;
        }
        std::lock_guard lock(gLendLock);
        if (token.empty() && method == L"GET" && !gLentAuth.empty() && std::chrono::steady_clock::now() < gLentUntil) {
            token = gLentAuth;
            gLentAuth.clear(); // one request
        }
        if (!token.empty()) {
            gLentRequests[request] = token;
            std::string line;
            for (wchar_t c : method + L" " + path.substr(0, 40)) line += c < 128 ? char(c) : '?';
            note("persona: {} goes with the account player's own sign-in", line);
        }
    }
    return request;
}
// Research: requests to Minecraft's authorization service (the multiplayer token), their bodies and answers with
// long values cut.
static std::string shapeOf(char const* data, size_t size) {
    std::string shape;
    bool        inString = false;
    int         run      = 0;
    for (size_t i = 0; i < size && shape.size() < 1500; ++i) {
        char ch = data[i];
        if (ch == '"') inString = !inString, run = 0;
        else if (inString && ++run > 40) continue;
        shape += ch;
    }
    return shape;
}
static bool isAuthRequest(void* request) {
    std::lock_guard lock(gHostLock);
    return gAuthRequests.contains(request);
}
static ll::memory::FuncPtr gWhRead = nullptr;
static int whReadDetour(void* request, void* buffer, uint32_t toRead, uint32_t* read) {
    int ok = reinterpret_cast<int (*)(void*, void*, uint32_t, uint32_t*)>(gWhRead)(request, buffer, toRead, read);
    if (ok && read && *read && isAuthRequest(request)) note("login: auth answer {}", shapeOf(static_cast<char const*>(buffer), *read));
    return ok;
}
static void rewriteBody(void* data, uint32_t size) {
    auto real = gRealXuid.load();
    if (!gActive || !real || !data || !size || size > (1u << 20)) return;
    auto from = std::to_string(real), to = std::to_string(gXuid);
    auto* text = static_cast<char*>(data);
    for (uint32_t i = 0; i + from.size() <= size; ++i)
        if (std::memcmp(text + i, from.data(), from.size()) == 0) {
            std::memcpy(text + i, to.data(), to.size());
            i += uint32_t(from.size()) - 1;
        }
}
static int whHeadersDetour(void* request, wchar_t const* headers, uint32_t length, uint32_t modifiers) {
    using Fn = int (*)(void*, wchar_t const*, uint32_t, uint32_t);
    if (auto token = headers ? lentRequest(request) : std::string{}; !token.empty()) {
        auto own = withLentAuth(length == uint32_t(-1) ? std::wstring(headers) : std::wstring(headers, length), token);
        if (own != std::wstring(headers, length == uint32_t(-1) ? wcslen(headers) : length)) note("persona: the request's sign-in is replaced");
        return reinterpret_cast<Fn>(gWhHeaders)(request, own.c_str(), uint32_t(-1), modifiers);
    }
    return reinterpret_cast<Fn>(gWhHeaders)(request, headers, length, modifiers);
}
static int whSendDetour(void* request, wchar_t const* headers, uint32_t headersLength, void* optional, uint32_t optionalLength, uint32_t total, uintptr_t context) {
    rewriteBody(optional, optionalLength);
    if (auto token = headers && headersLength ? lentRequest(request) : std::string{}; !token.empty()) {
        auto own = withLentAuth(headersLength == uint32_t(-1) ? std::wstring(headers) : std::wstring(headers, headersLength), token);
        note("persona: lent sign-in in the sent headers ({})", own.find(L"Authorization: MCToken") != std::wstring::npos ? "replaced" : "no authorization here");
        return reinterpret_cast<int (*)(void*, wchar_t const*, uint32_t, void*, uint32_t, uint32_t, uintptr_t)>(gWhSend)(
            request, own.c_str(), uint32_t(-1), optional, optionalLength, total, context);
    }
    if (optional && optionalLength && isAuthRequest(request)) note("login: auth request {}", shapeOf(static_cast<char const*>(optional), optionalLength));
    if (optional && optionalLength && optionalLength < 4096) { // research: the session/start body, with long values cut
        std::string body(static_cast<char const*>(optional), optionalLength);
        if (body.find("tokenType") != std::string::npos || body.find("\"device\"") != std::string::npos) {
            std::string shape;
            bool        inString = false;
            int         run      = 0;
            for (char ch : body) {
                if (ch == '"') inString = !inString, run = 0;
                else if (inString && ++run > 24) continue;
                shape += ch;
            }
            note("login: request body {}", shape);
        }
    }
    return reinterpret_cast<int (*)(void*, wchar_t const*, uint32_t, void*, uint32_t, uint32_t, uintptr_t)>(gWhSend)(request, headers, headersLength, optional, optionalLength, total,
                                                                                                                    context);
}
static int whWriteDetour(void* request, void* data, uint32_t size, uint32_t* written) {
    rewriteBody(data, size);
    if (data && size && size < 8192) {
        std::string_view body(static_cast<char const*>(data), size);
        if (body.find("\"tokenType\":\"PlayFab\"") != std::string_view::npos && body.find("\"device\"") != std::string_view::npos) {
            std::lock_guard lock(gSessionBodyLock);
            gSessionBody = body;
        }
    }
    if (data && size && isAuthRequest(request)) note("login: auth request (written) {}", shapeOf(static_cast<char const*>(data), size));
    return reinterpret_cast<int (*)(void*, void*, uint32_t, uint32_t*)>(gWhWrite)(request, data, size, written);
}

static ll::memory::FuncPtr gSetUrl = nullptr;
static ll::memory::FuncPtr gSetBytes = nullptr, gSetString = nullptr;
// The same for request bodies (the profile request lists the ids in its body). Both ids have the same length.
static std::string withOwnId(char const* data, size_t size) {
    std::string text(data, size);
    auto        real = gRealXuid.load();
    if (!real) return text;
    auto from = fmt::format("{}", real), to = fmt::format("{}", gXuid);
    for (auto at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) text.replace(at, from.size(), to);
    return text;
}
// Research: libHttpClient calls to Minecraft's authorization service (the multiplayer token): body and answer shapes.
static std::mutex          gAuthCallLock;
static std::set<uint64_t>  gAuthCalls;
static bool isAuthCall(uint64_t call) {
    std::lock_guard lock(gAuthCallLock);
    return gAuthCalls.contains(call);
}
static ll::memory::FuncPtr gGetResponse = nullptr;
// HCHttpCallResponseGetResponseString(call, char const** text)
static uint64_t getResponseDetour(uint64_t call, uint64_t out, uint64_t c, uint64_t d) {
    auto hr = reinterpret_cast<Fn4>(gGetResponse)(call, out, c, d);
    if (out && *reinterpret_cast<char const**>(out) && isAuthCall(call)) {
        auto text = *reinterpret_cast<char const**>(out);
        note("login: auth answer {}", shapeOf(text, std::strlen(text)));
    }
    return hr;
}
static uint64_t setBytesDetour(uint64_t call, uint64_t data, uint64_t size, uint64_t d) {
    if (data && size && isAuthCall(call)) note("login: auth request {}", shapeOf(reinterpret_cast<char const*>(data), size_t(uint32_t(size))));
    if (gActive && data && size < (1 << 20)) {
        auto text = withOwnId(reinterpret_cast<char const*>(data), size_t(uint32_t(size)));
        return reinterpret_cast<Fn4>(gSetBytes)(call, reinterpret_cast<uint64_t>(text.data()), text.size(), d);
    }
    return reinterpret_cast<Fn4>(gSetBytes)(call, data, size, d);
}
static uint64_t setStringDetour(uint64_t call, uint64_t data, uint64_t c, uint64_t d) {
    if (data && isAuthCall(call)) note("login: auth request {}", shapeOf(reinterpret_cast<char const*>(data), std::strlen(reinterpret_cast<char const*>(data))));
    if (gActive && data) {
        auto text = withOwnId(reinterpret_cast<char const*>(data), std::strlen(reinterpret_cast<char const*>(data)));
        return reinterpret_cast<Fn4>(gSetString)(call, reinterpret_cast<uint64_t>(text.c_str()), c, d);
    }
    return reinterpret_cast<Fn4>(gSetString)(call, data, c, d);
}
static uint64_t            setUrlDetour(uint64_t call, uint64_t method, uint64_t url, uint64_t d) {
    auto real = gRealXuid.load();
    static std::atomic<int> seen{0};
    if (url && ++seen <= 120) note("account: web address {}", std::string(reinterpret_cast<char const*>(url)).substr(0, 110));
    if (url && std::string_view(reinterpret_cast<char const*>(url)).find("player/inventory") != std::string_view::npos)
        note("purchases: inventory request made from{}", callers()); // research
    if (url && std::string_view(reinterpret_cast<char const*>(url)).find("authorization.franchise") != std::string_view::npos) {
        note("login: auth call {} {}", reinterpret_cast<char const*>(method ? method : reinterpret_cast<uint64_t>("?")), reinterpret_cast<char const*>(url));
        std::lock_guard lock(gAuthCallLock);
        gAuthCalls.insert(call);
    }
    if (gActive && real && url) {
        std::string text(reinterpret_cast<char const*>(url));
        auto        from = fmt::format("xuid({})", real), to = fmt::format("xuid({})", gXuid);
        if (auto at = text.find(from); at != std::string::npos) {
            while (at != std::string::npos) text.replace(at, from.size(), to), at = text.find(from, at + to.size());
            static std::atomic<int> count{0};
            if (++count <= 5) note("account: web address with the own id: {}", text);
            return reinterpret_cast<Fn4>(gSetUrl)(call, method, reinterpret_cast<uint64_t>(text.c_str()), d);
        }
    }
    return reinterpret_cast<Fn4>(gSetUrl)(call, method, url, d);
}

// XUserGetTokenAndSignatureAsync / ...ResultSize / ...Result: the async operation runs for the real user (it gives the
// game's callback its completion), and the answer the game reads is replaced by the token of the own account.
using TokenFn = long (*)(void*, int, char const*, char const*, size_t, void const*, size_t, void const*, void*);
static TokenFn                               gTokenOrig = nullptr;
static ll::memory::FuncPtr                   gSizeOrig = nullptr, gResultOrig = nullptr;
static std::mutex                                                     gPendingLock;
static std::map<void*, std::pair<std::string, std::shared_ptr<SlotAccount>>> gPending; // block -> {url, slot (null = primary)}
static std::map<void*, std::string>                                   gReady;   // block -> the header
static long tokenDetour(void* user, int options, char const* method, char const* url, size_t headers, void const* headerList, size_t bodySize,
                        void const* body, void* block) {
    if (auto slot = slotFor(reinterpret_cast<uint64_t>(user))) {
        slotUsed("a token", slot);
        auto real = gRealHandle.load();
        if (!real) return static_cast<long>(0x80004005); // E_FAIL: no real handle yet to safely carry the async call
        if (url && block) {
            std::lock_guard lock(gPendingLock);
            gPending[block] = {url, slot};
        }
        return gTokenOrig(real, options, method, url, headers, headerList, bodySize, body, block);
    }
    if (gActive && url && block) {
        std::lock_guard lock(gPendingLock);
        gPending[block] = {url, nullptr};
    }
    return gTokenOrig(user, options, method, url, headers, headerList, bodySize, body, block);
}
static uint64_t sizeDetour(uint64_t block, uint64_t size, uint64_t c, uint64_t d) {
    std::string                  url;
    std::shared_ptr<SlotAccount> slot;
    {
        std::lock_guard lock(gPendingLock);
        if (auto it = gPending.find(reinterpret_cast<void*>(block)); it != gPending.end()) {
            url  = it->second.first;
            slot = it->second.second;
        }
    }
    if (!url.empty() && size) {
        auto header = slot ? slotXsts(slot, relyingParty(url)) : xsts(relyingParty(url));
        if (!header.empty()) {
            std::lock_guard lock(gPendingLock);
            gPending.erase(reinterpret_cast<void*>(block));
            gReady[reinterpret_cast<void*>(block)] = header;
            *reinterpret_cast<size_t*>(size)       = 32 + header.size() + 1;
            return 0;
        }
        note("account: no own token for {}: the real one is used", url);
        std::lock_guard lock(gPendingLock);
        gPending.erase(reinterpret_cast<void*>(block));
    }
    return reinterpret_cast<Fn4>(gSizeOrig)(block, size, c, d);
}
// XUserGetTokenAndSignatureData: {size_t tokenCount; size_t signatureCount; char* token; char* signature;} then the text.
static uint64_t resultDetour(uint64_t block, uint64_t size, uint64_t buffer, uint64_t data, uint64_t used) {
    std::string header;
    {
        std::lock_guard lock(gPendingLock);
        if (auto it = gReady.find(reinterpret_cast<void*>(block)); it != gReady.end()) {
            header = it->second;
            gReady.erase(it);
        }
    }
    if (header.empty() || !buffer || !data || size < 32 + header.size() + 1)
        return reinterpret_cast<uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t)>(gResultOrig)(block, size, buffer, data, used);
    auto* words = reinterpret_cast<uint64_t*>(buffer);
    auto* text  = reinterpret_cast<char*>(buffer) + 32;
    std::memcpy(text, header.c_str(), header.size() + 1);
    words[0]                        = header.size() + 1;
    words[1]                        = 0;
    words[2]                        = reinterpret_cast<uint64_t>(text);
    words[3]                        = 0;
    *reinterpret_cast<void**>(data) = reinterpret_cast<void*>(buffer);
    if (used) *reinterpret_cast<size_t*>(used) = 32 + header.size() + 1;
    return 0;
}

// The rest of the XUser functions the game might call on a slot account's handle: never pass it to the real
// implementation (it is not a real handle), answer safely instead.
static ll::memory::FuncPtr gDupOrig = nullptr, gCloseOrig = nullptr, gCompareOrig = nullptr, gGuestOrig = nullptr, gStateOrig = nullptr,
                           gAgeOrig = nullptr, gPrivilegeOrig = nullptr;
// XUserGetAgeGroup(user, XUserAgeGroup* out): 3 is Adult
static uint64_t ageDetour(uint64_t user, uint64_t out, uint64_t c, uint64_t d) {
    if (auto slot = slotFor(user)) {
        slotUsed("its age group", slot);
        if (out) *reinterpret_cast<int*>(out) = 3;
        return 0;
    }
    return reinterpret_cast<Fn4>(gAgeOrig)(user, out, c, d);
}
// XUserCheckPrivilege(user, options, privilege, bool* hasPrivilege, XUserPrivilegeDenyReason* reason): a slot account
// may play multiplayer (the game checks this before a controller with a user can join split screen)
static uint64_t privilegeDetour(uint64_t user, uint64_t options, uint64_t privilege, uint64_t has, uint64_t reason) {
    if (auto slot = slotFor(user)) {
        slotUsed("a privilege", slot);
        if (has) *reinterpret_cast<uint8_t*>(has) = 1;
        if (reason) *reinterpret_cast<int*>(reason) = 0;
        return 0;
    }
    return reinterpret_cast<uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t)>(gPrivilegeOrig)(user, options, privilege, has, reason);
}
// XUserDuplicateHandle(user, XUserHandle* out)
static uint64_t dupDetour(uint64_t user, uint64_t out, uint64_t c, uint64_t d) {
    if (auto slot = slotFor(user)) {
        slotUsed("to duplicate", slot);
        if (out) *reinterpret_cast<uint64_t*>(out) = user;
        return 0;
    }
    return reinterpret_cast<Fn4>(gDupOrig)(user, out, c, d);
}
// XUserCloseHandle(user): a slot handle is never closed (it is kept for the whole session)
static uint64_t closeDetour(uint64_t user, uint64_t b, uint64_t c, uint64_t d) {
    return slotFor(user) ? 0 : reinterpret_cast<Fn4>(gCloseOrig)(user, b, c, d);
}
// int32_t XUserCompare(user1, user2): <0, 0 or >0. A slot handle is equal only to itself (answering "equal" made the
// game give the slot account's controller to player 1, whose real user it was compared with).
static uint64_t compareDetour(uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    if (slotFor(a) || slotFor(b)) return a == b ? 0 : static_cast<uint64_t>(int64_t(a < b ? -1 : 1));
    return reinterpret_cast<Fn4>(gCompareOrig)(a, b, c, d);
}
// XUserGetIsGuest(user, bool* out): a slot account is a real, signed-in Microsoft account, never a guest
static uint64_t guestDetour(uint64_t user, uint64_t out, uint64_t c, uint64_t d) {
    if (auto slot = slotFor(user)) {
        slotUsed("if it is a guest", slot);
        if (out) *reinterpret_cast<uint8_t*>(out) = 0;
        return 0;
    }
    return reinterpret_cast<Fn4>(gGuestOrig)(user, out, c, d);
}
// XUserGetState(user, int* out): 0 is XUserState::SignedIn
static uint64_t stateDetour(uint64_t user, uint64_t out, uint64_t c, uint64_t d) {
    if (auto slot = slotFor(user)) {
        slotUsed("its state", slot);
        if (out) *reinterpret_cast<int*>(out) = 0;
        return 0;
    }
    return reinterpret_cast<Fn4>(gStateOrig)(user, out, c, d);
}

template <class F> static bool hookFn(uintptr_t at, F detour, ll::memory::FuncPtr* orig) {
    return at && ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(at), reinterpret_cast<ll::memory::FuncPtr>(detour), orig, ll::memory::HookPriority::Normal) == 0;
}

static void install() {
    load();
    gActive = !gRefresh.empty() && gXuid != 0 && configFlag("ownAccount");
    if (!configFlag("ownAccount")) return;
    gNeedLogin = true; // ownAccount mode: addAsyncDetour never falls through to the real Windows account picker
    if (!gActive) note("account: ownAccount is on but no account is signed in: the game starts signed out");
    findOwnLocalId();
    hookFn(findWrapper(kUserGuid, 0x108), &registerDetour, &gRegisterOrig);
    hookFn(findWrapper(kUserGuid, 0x40), &addResultDetour, &gAddResultOrig);
    auto tags = findWrappers(kUserGuid, 0x18);
    if (tags.size() > 1) hookFn(tags[1], &gamertagDetour, &gGetTag);
    // "Login with Xbox" for another split-screen player uses a slot account (a handle this mod invents, never a real
    // one): safe only once every other function the game might call on it is covered, so it never reaches the real
    // implementation with a handle it does not recognise.
    gSlotSafetyReady = !tags.empty() && hookFn(tags[0], &dupDetour, &gDupOrig) && hookFn(findWrapper(kUserGuid, 0x20), &closeDetour, &gCloseOrig)
                       && hookFn(findWrapper(kUserGuid, 0x28), &compareDetour, &gCompareOrig)
                       && hookFn(findWrapper(kUserGuid, 0x60), &guestDetour, &gGuestOrig) && hookFn(findWrapper(kUserGuid, 0x68), &stateDetour, &gStateOrig)
                       && hookFn(findWrapper(kUserGuid, 0x98), &ageDetour, &gAgeOrig) && hookFn(findWrapper(kUserGuid, 0xA0), &privilegeDetour, &gPrivilegeOrig);
    if (!gSlotSafetyReady) note("account: a split-screen player's own account is not available: some of the game's user functions were not found");
    bool ok = hookFn(findWrapper(kUserGuid, 0x58), &idDetour, &gGetId) && hookFn(findWrapper(kUserGuid, 0x48), &localIdDetour, &gGetLocalId)
              && hookFn(findWrapper(kUserGuid, 0xB8), &tokenDetour, reinterpret_cast<ll::memory::FuncPtr*>(&gTokenOrig))
              && hookFn(findWrapper(kUserGuid, 0xC0), &sizeDetour, &gSizeOrig) && hookFn(findWrapper(kUserGuid, 0xC8), &resultDetour, &gResultOrig);
    if (auto lib = GetModuleHandleA("libHttpClient.dll"))
        if (auto fn = reinterpret_cast<uintptr_t>(GetProcAddress(lib, "HCHttpCallRequestSetUrl"))) ok = hookFn(fn, &setUrlDetour, &gSetUrl) && ok;
        else note("account: libHttpClient's HCHttpCallRequestSetUrl was not found");
    if (auto lib = GetModuleHandleA("winhttp.dll")) {
        hookFn(reinterpret_cast<uintptr_t>(GetProcAddress(lib, "WinHttpConnect")), &whConnectDetour, &gWhConnect);
        hookFn(reinterpret_cast<uintptr_t>(GetProcAddress(lib, "WinHttpOpenRequest")), &whOpenDetour, &gWhOpen);
        hookFn(reinterpret_cast<uintptr_t>(GetProcAddress(lib, "WinHttpSendRequest")), &whSendDetour, &gWhSend);
        hookFn(reinterpret_cast<uintptr_t>(GetProcAddress(lib, "WinHttpAddRequestHeaders")), &whHeadersDetour, &gWhHeaders);
        ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x633F8C0), reinterpret_cast<ll::memory::FuncPtr>(&refreshInventoryDetour),
                         &gRefreshInventoryOrig, ll::memory::HookPriority::Normal); // 1.26.60 only
        ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x632EB20), reinterpret_cast<ll::memory::FuncPtr>(&entRefreshDetour),
                         &gEntRefreshOrig, ll::memory::HookPriority::Normal); // 1.26.60 only
        ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x63436E0), reinterpret_cast<ll::memory::FuncPtr>(&sessionChangedDetour),
                         &gSessionChangedOrig, ll::memory::HookPriority::Normal); // 1.26.60 only
        hookFn(reinterpret_cast<uintptr_t>(GetProcAddress(lib, "WinHttpWriteData")), &whWriteDetour, &gWhWrite);
        hookFn(reinterpret_cast<uintptr_t>(GetProcAddress(lib, "WinHttpReadData")), &whReadDetour, &gWhRead);
    }
    if (auto lib = GetModuleHandleA("libHttpClient.dll")) {
        hookFn(reinterpret_cast<uintptr_t>(GetProcAddress(lib, "HCHttpCallRequestSetRequestBodyBytes")), &setBytesDetour, &gSetBytes);
        hookFn(reinterpret_cast<uintptr_t>(GetProcAddress(lib, "HCHttpCallRequestSetRequestBodyString")), &setStringDetour, &gSetString);
        hookFn(reinterpret_cast<uintptr_t>(GetProcAddress(lib, "HCHttpCallResponseGetResponseString")), &getResponseDetour, &gGetResponse);
    }
    note("account: own account {} ({}): {}", gGamertag, gXuid, ok ? "the game gets this id and its tokens" : "ERROR: some of the game's user functions were not found");
    if (!ok) gActive = false;
    if (!ok) gNeedLogin = false;
}
} // namespace own

static void install() {
    auto file = MyMod::getInstance().getSelf().getModDir() / "config.json";
    if (!std::filesystem::exists(file)) {
        std::error_code ignored;
        std::filesystem::create_directories(file.parent_path(), ignored);
        std::ofstream(file) << "{\n  \"askAccount\": false\n}\n";
    }
    showSignOutRow();
    own::install();
    gAsk    = configFlag("askAccount");
    auto fn = findAddAsync();
    if (!fn) return note("account: the game's XUserAddAsync was not found: no account picker");
    if (ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(fn), reinterpret_cast<ll::memory::FuncPtr>(&addAsyncDetour), &gAddAsync,
                         ll::memory::HookPriority::Normal)
        != 0)
        return note("account: ERROR: could not hook XUserAddAsync");
    note("account: XUserAddAsync at rva {:X}; askAccount is {}", fn - gameBase(),
         gAsk ? "on: the Windows account picker shows at start" : "off: the Xbox app's account is used at start");
}
} // namespace account

// ---- Two monitors: the game window spans two screens, and players 1 and 2 each get one of them ----
// The window is made as big as the two screens together (the game keeps it at the size of one screen otherwise),
// and each of the two players' viewports is set to the rectangle of their screen inside it.
static std::atomic_bool gSpan = false;
static RECT             gSpanRect{};     // the window's rectangle while it spans (virtual desktop coordinates)
static RECT             gScreens[2]{};   // player 1's screen, player 2's screen
static HWND             gWindow = nullptr;
static WNDPROC          gOldProc = nullptr;
static RECT             gSavedRect{};
static LONG_PTR         gSavedStyle = 0;
static bool             gSavedMaximized = false;

static LRESULT CALLBACK spanProc(HWND window, UINT message, WPARAM w, LPARAM l) {
    if (gSpan && message == WM_GETMINMAXINFO) { // the size limit is the screen's: let the window be as big as both
        auto* info            = reinterpret_cast<MINMAXINFO*>(l);
        long  width           = gSpanRect.right - gSpanRect.left, height = gSpanRect.bottom - gSpanRect.top;
        info->ptMaxPosition   = {gSpanRect.left, gSpanRect.top};
        info->ptMaxSize       = {width, height};
        info->ptMaxTrackSize  = {width, height};
        return 0;
    }
    return CallWindowProcW(gOldProc, window, message, w, l);
}

static HWND findGameWindow() {
    HWND found = nullptr;
    long best  = 0;
    struct Ctx {
        HWND* found;
        long* best;
    } ctx{&found, &best};
    EnumWindows(
        [](HWND window, LPARAM l) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(l);
            DWORD pid = 0;
            GetWindowThreadProcessId(window, &pid);
            RECT r;
            if (pid != GetCurrentProcessId() || !IsWindowVisible(window) || GetWindow(window, GW_OWNER)
                || !GetWindowRect(window, &r))
                return TRUE;
            if (long area = (r.right - r.left) * (r.bottom - r.top); area > *c->best) *c->best = area, *c->found = window;
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx)
    );
    return found;
}

static void spanMonitors(bool on) {
    HWND window = gWindow ? gWindow : findGameWindow();
    if (!window) return note("span: the game window was not found");
    gWindow = window;
    if (on && !gSpan) {
        std::vector<RECT> screens;
        EnumDisplayMonitors(
            nullptr, nullptr,
            [](HMONITOR, HDC, LPRECT r, LPARAM l) -> BOOL {
                reinterpret_cast<std::vector<RECT>*>(l)->push_back(*r);
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&screens)
        );
        std::sort(screens.begin(), screens.end(), [](RECT const& a, RECT const& b) { return a.left < b.left; });
        if (screens.size() < 2) return note("span: only {} screen(s): nothing to span", screens.size());
        RECT current;
        GetWindowRect(window, &current);
        POINT middle{(current.left + current.right) / 2, (current.top + current.bottom) / 2};
        size_t first = 0; // player 1's screen: the one the window is on
        for (size_t i = 0; i < screens.size(); ++i)
            if (PtInRect(&screens[i], middle)) first = i;
        size_t second = first + 1 < screens.size() ? first + 1 : first - 1; // player 2's: the next one to the right, or left
        gScreens[0]   = screens[first];
        gScreens[1]   = screens[second];
        UnionRect(&gSpanRect, &gScreens[0], &gScreens[1]);
        gSavedRect      = current;
        gSavedStyle     = GetWindowLongPtrW(window, GWL_STYLE);
        gSavedMaximized = IsZoomed(window);
        if (!gOldProc) gOldProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&spanProc)));
        gSpan = true;
        if (gSavedMaximized) ShowWindow(window, SW_RESTORE);
        SetWindowLongPtrW(window, GWL_STYLE, (gSavedStyle & ~(WS_CAPTION | WS_THICKFRAME | WS_MAXIMIZEBOX | WS_MINIMIZEBOX)) | WS_POPUP);
        SetWindowPos(window, HWND_TOP, gSpanRect.left, gSpanRect.top, gSpanRect.right - gSpanRect.left,
                     gSpanRect.bottom - gSpanRect.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        RECT now;
        GetWindowRect(window, &now);
        note("span: screens {}x{} at {},{} (player 1) and {}x{} at {},{} (player 2); the window is now {}x{} at {},{}",
             gScreens[0].right - gScreens[0].left, gScreens[0].bottom - gScreens[0].top, gScreens[0].left, gScreens[0].top,
             gScreens[1].right - gScreens[1].left, gScreens[1].bottom - gScreens[1].top, gScreens[1].left, gScreens[1].top,
             now.right - now.left, now.bottom - now.top, now.left, now.top);
    } else if (!on && gSpan) {
        gSpan = false;
        SetWindowLongPtrW(window, GWL_STYLE, gSavedStyle);
        SetWindowPos(window, HWND_NOTOPMOST, gSavedRect.left, gSavedRect.top, gSavedRect.right - gSavedRect.left,
                     gSavedRect.bottom - gSavedRect.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        if (gSavedMaximized) ShowWindow(window, SW_MAXIMIZE);
        note("span: the window is back on one screen");
    }
}

// research: who reads a player's viewport (getViewportInfo, getNormalizedViewportSize, getNormalizedUICursorTransform);
// each caller logged once
template <int K>
static uintptr_t viewGetDetour(Args8 a, Args8 b, Args8 c, Args8 d) {
    static char const* names[] = {"getViewportInfo", "getNormalizedViewportSize", "getNormalizedUICursorTransform"};
    auto               from    = uintptr_t(_ReturnAddress()) - gameBase();
    {
        static std::mutex                 m;
        static std::set<uintptr_t>        seen;
        std::lock_guard                   lock(m);
        if (seen.size() < 64 && seen.insert(from).second) note("viewget: {} from {:X} client {:X}", names[K], from, uintptr_t(a));
    }
    return reinterpret_cast<uintptr_t (*)(Args8, Args8, Args8, Args8)>(gCfg[names[K]].origin)(a, b, c, d);
}
// cohtml (Ore UI) View::MouseEvent, in cohtml.WindowsDesktop.dll at rva 557960 (this, MouseEventData const*, ...): Ore UI
// menus (settings) get the mouse here in window pixels, as if the player's part started at the window's top left.
// Here x, y (ints at +8, +0xC) are moved by player 1's offset (the view is the size of player 1's part); "cohfix 0" leaves
// them, "ptrlog N" logs the events.
static ll::memory::FuncPtr gCohMouseOrig = nullptr;
static uintptr_t cohMouseDetour(Args8 view, Args8 data, Args8 c, Args8 d, Args8 e) { // e: 5th argument, read at [rbp+0x7f]
    auto orig = reinterpret_cast<uintptr_t (*)(Args8, Args8, Args8, Args8, Args8)>(gCohMouseOrig);
    if (!data) return orig(view, data, c, d, e);
    auto in = reinterpret_cast<int const*>(data);
    if (gPtrLog > 0 && gPtrLog-- > 0)
        note("ptrlog: cohtml view {:X} mouse {} {} {} {} {} {} {} {}", uintptr_t(view), in[0], in[1], in[2], in[3], in[4], in[5], in[6], in[7]);
    auto client = ll::service::getClientInstance();
    if (!gCohFix || !client || !client->isSplitScreenActive()) return orig(view, data, c, d, e);
    auto& info = client->getViewportInfo();
    int   copy[16];
    std::memcpy(copy, in, sizeof(copy));
    copy[2] -= int(info.offset->x), copy[3] -= int(info.offset->y);
    if (gPtrLog > 0 && gPtrLog-- > 0) note("ptrlog: cohtml now {} {}", copy[2], copy[3]);
    // a point outside player 1's part is not on their menu (another player's screen is there)
    if (copy[2] < 0 || copy[3] < 0 || copy[2] >= info.size->x || copy[3] >= info.size->y) return 1;
    return orig(view, reinterpret_cast<Args8>(copy), c, d, e);
}
// ClientInstance::setViewportInfo: while the window spans, players 1 and 2 get their screen's rectangle.
static void setViewportDetour(void* self, mce::ViewportInfo const& info) {
    auto original = reinterpret_cast<void (*)(void*, mce::ViewportInfo const&)>(gCfg["setViewportInfo"].origin);
    int  sub      = -1;
    if (auto client = ll::service::getClientInstance())
        for (auto& [id, other] : client->getMinecraftGame().getClientInstanceMap())
            if (other && other.get() == self) sub = int(id);
    { // research: each player's viewport, once per value
        static std::set<std::string> seen;
        auto line = fmt::format("viewport: player {} asked for size {} x {} offset {} , {} from {:X}", sub + 1, info.size->x, info.size->y,
                                info.offset->x, info.offset->y, uintptr_t(_ReturnAddress()) - gameBase());
        if (seen.size() < 200 && seen.insert(line).second) note("{}", line);
    }
    // research "fix3" bit 64: player 1's per-frame viewport (4E0E13B / 4E0E1F8) the size of the half, for the call only
    if (gFix3 & 64 && gSplitCount == 3 && gLayout3 && sub == 0) {
        auto from = uintptr_t(_ReturnAddress()) - gameBase();
        if (from == 0x4E0E13B || from == 0x4E0E1F8) {
            float& side = const_cast<float&>(gDirection == 1 ? info.size->y : info.size->x);
            float  was  = side;
            side *= 2;
            original(self, info);
            side = was;
            return;
        }
    }
    if (gVpi3 && gSplitCount == 3 && gLayout3 && sub == 0 && uintptr_t(_ReturnAddress()) - gameBase() == 0x65AACDD) { // research "vpi3 1": player 1's viewport the size of a quarter
        // the size is held by pointer: change it for the call only
        float& side = const_cast<float&>(gDirection == 1 ? info.size->y : info.size->x);
        float  was  = side;
        side *= 0.5f;
        original(self, info);
        side = was;
        return;
    }
    if (!gSpan || (sub != 0 && sub != 1)) return original(self, info);
    auto&               screen = gScreens[sub];
    float               width = float(screen.right - screen.left), height = float(screen.bottom - screen.top);
    float               total = float(gSpanRect.bottom - gSpanRect.top);
    float               x     = float(screen.left - gSpanRect.left), y = float(screen.top - gSpanRect.top);
    mce::ViewportInfo   changed = info;
    changed.size->x             = width;
    changed.size->y             = height;
    changed.offset->x           = x;
    changed.offset->y           = gViewportFromTop ? y : total - y - height;
    original(self, changed);
}

// Gamepads are sorted into players when they connect, which happens before enable(), so hook as early as possible.
// While AppPlatform is being constructed its vtable pointer still moves from base to derived class, so re-hook
// whenever the slot no longer holds our detour, and put the base class slot back.
static void hookPlatform() {
    static std::mutex                 m;
    static ll::memory::FuncPtr*       hooked = nullptr;
    std::lock_guard                   lock(m);
    auto                              platform = ll::service::getAppPlatform();
    if (!platform) return;
    auto slot = hookSlot(platform.as_ptr(), &AppPlatform::allowSplitScreen, fn(&allowSplitScreenDetour), "allowSplitScreen");
    if (slot && slot != hooked && hooked) {
        auto old = std::find_if(gHooks.begin(), gHooks.end(), [](auto& h) { return h.slot == hooked; });
        if (old != gHooks.end()) {
            ll::memory::modify(old->slot, sizeof(*old->slot), [&] { *old->slot = old->original; });
            gHooks.erase(old);
        }
    }
    if (slot) hooked = slot;
    gPlatformHooked = slot != nullptr;
}

// The game's GameInput device-status callback hands new controllers to players. Found without addresses: it is the
// function that tests GameInputKindGamepad and directly calls another function that does too (adding the device).
static uintptr_t findDeviceCallback() {
    auto mod = gameBase();
    auto nt  = reinterpret_cast<IMAGE_NT_HEADERS const*>(mod + reinterpret_cast<IMAGE_DOS_HEADER const*>(mod)->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    std::map<uintptr_t, size_t> gamepadFns; // begin -> size
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (!(sec->Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        auto text = reinterpret_cast<uint8_t const*>(mod + sec->VirtualAddress);
        for (size_t p = 6; p + 4 <= sec->Misc.VirtualSize; ++p) {
            if (text[p + 2] != 0x04 || text[p] != 0 || text[p + 1] != 0 || text[p + 3] != 0) continue;
            if (text[p - 2] != 0xF7 && text[p - 3] != 0xF7 && text[p - 6] != 0xF7) continue;
            uintptr_t begin = 0;
            if (auto fn = functionAt(reinterpret_cast<uintptr_t>(text + p), begin))
                gamepadFns[begin] = fn->EndAddress - fn->BeginAddress;
        }
    }
    for (auto& [begin, size] : gamepadFns) {
        auto body = reinterpret_cast<uint8_t const*>(begin);
        for (size_t p = 0; p + 5 <= size; ++p)
            if (body[p] == 0xE8) {
                auto target = begin + p + 5 + *reinterpret_cast<int32_t const*>(body + p + 1);
                if (target != begin && gamepadFns.contains(target)) return begin;
            }
    }
    return 0;
}

// On PC every controller is linked to the one signed-in Xbox user, and the game sends a device of a known user to
// that user's player (player 1), dropping it if player 1 already has a gamepad. Devices without a user take the
// console route instead: a free player slot, else a new player. So while the game sorts a gamepad, its user lookup
// (XUserFindForDevice, called only from this callback) reports no user.
static thread_local bool  tHideUser      = false;
static thread_local void* tUserForDevice = nullptr; // the user the device being connected belongs to (a second account)

using FindUser = long (*)(void const*, void**);
static FindUser gFindUser = nullptr;

static long findUserDetour(void const* deviceId, void** user) {
    if (tUserForDevice) {
        *user = tUserForDevice;
        note("account: the device is given the signed-in user {}", tUserForDevice);
        return 0;
    }
    if (!tHideUser) return gFindUser(deviceId, user);
    *user = nullptr;
    return static_cast<long>(0x8007048F); // HRESULT_FROM_WIN32(ERROR_DEVICE_NOT_CONNECTED)
}

// The lookup is the call right after "add rcx, 3Ah" (the device id inside GameInputDeviceInfo).
static uintptr_t findUserLookup(uintptr_t callback) {
    uintptr_t begin = 0;
    auto      fn    = functionAt(callback, begin);
    if (!fn) return 0;
    auto body = reinterpret_cast<uint8_t const*>(begin);
    auto size = fn->EndAddress - fn->BeginAddress;
    for (size_t p = 0; p + 4 <= size; ++p) {
        if (std::memcmp(body + p, "\x48\x83\xC1\x3A", 4) != 0) continue;
        for (size_t q = p + 4; q < p + 24 && q + 5 <= size; ++q)
            if (body[q] == 0xE8) return begin + q + 5 + *reinterpret_cast<int32_t const*>(body + q + 1);
    }
    return 0;
}

// GameInputDeviceInfo::supportedInput, at the offset the game's own code reads it.
static uint32_t* supportedInput(void* device) {
    using GetInfo     = long (*)(void*, uint8_t const**);
    uint8_t const* info = nullptr;
    auto           fn   = reinterpret_cast<GetInfo>((*reinterpret_cast<void***>(device))[3]);
    return fn(device, &info) >= 0 && info ? const_cast<uint32_t*>(reinterpret_cast<uint32_t const*>(info + 0x60)) : nullptr;
}

constexpr uint32_t kKindKeyboardMouse = 0x30, kKindGamepad = 0x40000;

// Some gamepads (e.g. 8BitDo) also report mouse input. The game always gives keyboard/mouse devices to player 1,
// so such a pad could never get a player of its own. Treat a gamepad as a gamepad only.
static bool asPureGamepad(void* device) {
    auto kinds = supportedInput(device);
    if (!kinds || !(*kinds & kKindGamepad)) return false;
    if (*kinds & kKindKeyboardMouse) {
        note("device {}: gamepad also reports keyboard/mouse ({:X}), ignoring that", deviceName(device), *kinds);
        ll::memory::modify(kinds, sizeof(*kinds), [&] { *kinds &= ~kKindKeyboardMouse; });
    }
    return true;
}

using DeviceCallback = void (*)(uint64_t, void*, void*, uint64_t, uint32_t, uint32_t);
static DeviceCallback gDeviceCallback = nullptr;

// ---- Player picker: a connected controller can take over any player without a controller, or start a new one ----


struct LastConnect {
    uint64_t token = 0, time = 0;
    void*    context = nullptr;
};
static LastConnect gLastConnect;

static void fireConnection(IClientInstance& client, bool connected, int id) {
    auto input = client.getMinecraftInput();
    if (!input || !input->mInputHandler.get()) return;
    if (auto& callback = input->mInputHandler.get()->mControllerConnectionStateChangeHandler.get())
        callback(client, connected, id);
}

using ClientMap = std::map<SubClientId, std::shared_ptr<IClientInstance>>;
static int accountSub(ClientMap const& clients, SubClientId leaving);

static IClientInstance* clientWithController(ClientMap const& clients, int id) {
    for (auto& [sub, client] : clients)
        if (client && client->getControllerId() == id) return client.get();
    return nullptr;
}

// The controller in slot `from` moves to slot `to` (the two slots trade their gamepads).
// `announceLoss`: tell the player left in `from` that their controller is gone (false when only giving back a
// controller that was lent for a menu).
static void moveController(IMinecraftGame& game, int from, int to, bool announceLoss = true) {
    auto handler = controllerHandler();
    if (!handler) return;
    {
        std::lock_guard lock(*handler->mPlayerInputsLock);
        auto&           inputs = *handler->mPlayerInputs;
        if (!inputs.contains(from) || !inputs.contains(to)) return note("picker: no slot {} or {}", from, to);
        std::swap(inputs.at(from).mGamepadSupport, inputs.at(to).mGamepadSupport);
        for (int id : {from, to})
            inputs.at(id).mConnectionState = gamepadsOf(inputs.at(id)).empty() ? PlayerInputConnectionState::Disconnected
                                                                               : PlayerInputConnectionState::Connected;
    }
    note("picker: controller moved from slot {} to slot {}", from, to);
    auto clients = game.getClientInstanceMap();
    if (auto c = clientWithController(clients, to)) fireConnection(*c, true, to);
    if (auto c = clientWithController(clients, from); c && announceLoss) fireConnection(*c, false, from);
}

// Outside a world player 1 has a controller if there is one: when player 1's slot has none and another slot has, that
// controller goes to player 1.
static void restoreFirstController(IMinecraftGame& game) {
    auto handler = controllerHandler();
    if (!handler) return;
    int from = -1;
    {
        std::unique_lock lock(*handler->mPlayerInputsLock, std::try_to_lock);
        if (!lock) return;
        auto& inputs = *handler->mPlayerInputs;
        if (!inputs.contains(0) || !gamepadsOf(inputs.at(0)).empty()) return;
        for (auto& [id, input] : inputs)
            if (id > 0 && !gamepadsOf(input).empty()) {
                from = id;
                break;
            }
    }
    if (from < 0) return;
    note("controller {} goes back to player 1 (no world is open)", from);
    moveController(game, from, 0, false);
}

// The controller in slot `from` gets a slot of its own; the game then shows its "press to join" prompt.
static void newPlayerFor(IMinecraftGame& game, int from, void* device) {
    auto handler = controllerHandler();
    if (!handler || !gLastConnect.context) return;
    std::set<int> players;
    {
        std::lock_guard idsLock(gPlayerIdsLock);
        players = gPlayerIds;
    }
    // The game hands a connecting controller to the first slot that has an Xbox user and no controller (player 1's
    // slot, or the one it just left). Hide every user during the reconnect, and lend player 1's to an empty slot
    // without a player if there is one, so the controller lands there or in a new slot.
    std::vector<std::pair<void**, void*>> hidden;
    {
        std::lock_guard lock(*handler->mPlayerInputsLock);
        auto&           inputs = *handler->mPlayerInputs;
        if (!inputs.contains(from)) return;
        // shortcut: the slot's gamepad list object is left allocated (its destructor has no address in LeviLamina);
        // a few bytes and one device reference per "New player" choice.
        (void)inputs.at(from).mGamepadSupport.release();
        inputs.at(from).mConnectionState = PlayerInputConnectionState::Disconnected;
        void* user = nullptr;
        for (auto& [id, input] : inputs) {
            auto u = reinterpret_cast<void**>(&input.mMappedUser);
            if (id == 0) user = *u;
            if (*u) hidden.emplace_back(u, *u), *u = nullptr;
        }
        for (auto& [id, input] : inputs)
            if (id != from && user && !players.contains(id) && gamepadsOf(input).empty()) {
                auto u = reinterpret_cast<void**>(&input.mMappedUser);
                hidden.emplace_back(u, nullptr);
                *u = user;
                break;
            }
    }
    // Tell the player in `from` that their controller is gone, except player 1: they keep keyboard and mouse, and a
    // "lost" player 1 showed the game's "connect your controller" screen and never the "Join as Player" prompt.
    if (from != 0)
        if (auto c = clientWithController(game.getClientInstanceMap(), from)) fireConnection(*c, false, from);
    tHideUser = true;
    gDeviceCallback(gLastConnect.token, gLastConnect.context, device, gLastConnect.time, 1, 0); // connect it again
    tHideUser = false;
    {
        std::lock_guard lock(*handler->mPlayerInputsLock);
        for (auto& [u, value] : hidden) *u = value;
        // Player 1 keeps keyboard and mouse, so their slot is still connected. Left "disconnected", the game hid its
        // "Join as Player" prompt from player 1's screen.
        if (from == 0 && handler->mPlayerInputs->contains(0))
            handler->mPlayerInputs->at(0).mConnectionState = PlayerInputConnectionState::Connected;
    }
    note("picker: controller left slot {} for a new player", from);
}

static int slotOfDevice(void* device) {
    auto handler = controllerHandler();
    if (!handler) return -1;
    std::lock_guard lock(*handler->mPlayerInputsLock);
    for (auto& [id, input] : *handler->mPlayerInputs)
        for (auto d : gamepadsOf(input))
            if (d == device) return id;
    return -1;
}

// Which saved local player (sub id) the next joining player becomes; -1 lets the game pick the lowest free one.
static std::atomic<int> gWantedSub = -1;

using TryGetSubId = bool (*)(void*, int, SubClientId&, bool);
static TryGetSubId gTryGetSubId = nullptr;

// MinecraftGame::tryGetIdForNewSubClient: hand out the wanted saved player instead of the lowest free one.
static bool tryGetSubIdDetour(void* game, int controllerId, SubClientId& out, bool initialCheck) {
    bool ok   = gTryGetSubId(game, controllerId, out, initialCheck);
    int  want = gWantedSub;
    if (ok && want > 0) { // the join itself asks with initialCheck set too
        auto clients = static_cast<IMinecraftGame*>(game)->getClientInstanceMap();
        if (!clients.contains(SubClientId(want))) out = SubClientId(want);
    }
    return ok;
}

// "SnakyWarrior (2)": the game names local players after the gamertag without its number suffix.
// `asLocal`: the saved local player of that sub, even while a signed-in account plays there.
static std::string localName(ClientMap const& clients, int sub, bool asLocal = false) {
    if (auto it = clients.find(SubClientId(sub)); !asLocal && it != clients.end() && it->second)
        if (auto account = account::own::accountOfController(it->second->getControllerId())) return account->gamertag;
    if (sub == 0)
        if (auto it = clients.find(SubClientId::PrimaryClient); it != clients.end() && it->second && it->second->getLocalPlayer())
            return it->second->getLocalPlayer()->getRealName();
    std::string base;
    for (auto& [id, client] : clients) {
        if (!client || !client->getLocalPlayer()) continue;
        auto name = client->getLocalPlayer()->getRealName();
        if (id != SubClientId::PrimaryClient) {
            if (auto cut = name.rfind(" ("); cut != std::string::npos) return fmt::format("{} ({})", name.substr(0, cut), sub);
        } else {
            base = name;
            while (!base.empty() && std::isdigit(static_cast<unsigned char>(base.back()))) base.pop_back();
        }
    }
    return fmt::format("{} ({})", base, sub);
}

static Player* serverPlayer(SubClientId sub) {
    Player* found = nullptr;
    if (auto level = ll::service::getLevel())
        level->forEachPlayer([&](Player& player) {
            if (player.getClientSubId() != sub) return true;
            found = &player;
            return false;
        });
    return found;
}

// Research: the game's user manager (IMinecraftGame vtable +0x198 hands it out) decides at +0xD8 whether a joining
// controller needs a sign-in first and starts one at +0x50 (see addSubClientInstanceAndAssociateToUser at rva 877380).
// Both are logged to see why a controller with a slot account does not get a player.
static ll::memory::FuncPtr gUmNeedsOrig = nullptr, gUmSignInOrig = nullptr, gUm28Orig = nullptr, gUm130Orig = nullptr;
// tryGetIdForNewSubClient (rva 876D80) needs +0x28(controller) true and +0x130(controller) false
static uint64_t um28Detour(void* self, uint64_t controller, uint64_t c, uint64_t d) {
    auto r = reinterpret_cast<uint64_t (*)(void*, uint64_t, uint64_t, uint64_t)>(gUm28Orig)(self, controller, c, d);
    // A controller signed in with its own account may always join again (after Save & Exit its player had left, and
    // the game only lets the one controller it last allowed join).
    if (!(r & 0xFF) && account::own::controllerSignedIn(int(controller))) return 1;
    return r;
}
static uint64_t um130Detour(void* self, uint64_t controller, uint64_t c, uint64_t d) {
    auto r = reinterpret_cast<uint64_t (*)(void*, uint64_t, uint64_t, uint64_t)>(gUm130Orig)(self, controller, c, d);
    return r;
}
static uint64_t umNeedsDetour(void* self, uint64_t controller, uint64_t flag, uint64_t d) {
    auto r = reinterpret_cast<uint64_t (*)(void*, uint64_t, uint64_t, uint64_t)>(gUmNeedsOrig)(self, controller, flag, d);
    note("users: +0xD8(controller {}, {}) -> {}", int(controller), flag & 0xFF, r & 0xFF);
    return r;
}
static uint64_t umSignInDetour(void* self, uint64_t a, uint64_t controller, uint64_t d) {
    note("users: +0x50(controller {}) starts a sign-in", int(controller));
    return reinterpret_cast<uint64_t (*)(void*, uint64_t, uint64_t, uint64_t)>(gUmSignInOrig)(self, a, controller, d);
}
// The object IMinecraftGame hands out at vtable +0x198 lets only one controller start a new player: +0x28(controller)
// is true for the id stored at +0x1EC (or any, when -1), and +0x30(controller) stores it - the game does so when Start
// is pressed. A controller that signed in moved to another slot, so that slot is made the one allowed to join.
static void allowJoinFor(IMinecraftGame& game, int controller) {
    struct Out {
        void* a = nullptr;
        void* b = nullptr;
        void* obj = nullptr;
        void* d = nullptr;
    } out;
    reinterpret_cast<void (*)(void*, Out*)>((*reinterpret_cast<void***>(&game))[0x198 / 8])(&game, &out);
    if (!out.obj) return note("account: the platform object was not found: controller {} may not be able to join", controller);
    reinterpret_cast<void (*)(void*, int)>((*reinterpret_cast<void***>(out.obj))[0x30 / 8])(out.obj, controller);
}
static void traceUserManager(IMinecraftGame& game) {
    static bool done = false;
    if (done) return;
    done = true;
    struct Out {
        void* a = nullptr;
        void* b = nullptr;
        void* obj = nullptr;
        void* d = nullptr;
    } out;
    auto get = reinterpret_cast<void (*)(void*, Out*)>((*reinterpret_cast<void***>(&game))[0x198 / 8]);
    get(&game, &out);
    if (!out.obj) return note("users: no user manager");
    auto vtable = *reinterpret_cast<ll::memory::FuncPtr**>(out.obj);
    for (auto [index, detour, orig] : {std::tuple{0xD8 / 8, reinterpret_cast<ll::memory::FuncPtr>(&umNeedsDetour), &gUmNeedsOrig},
                                       std::tuple{0x50 / 8, reinterpret_cast<ll::memory::FuncPtr>(&umSignInDetour), &gUmSignInOrig},
                                       std::tuple{0x28 / 8, reinterpret_cast<ll::memory::FuncPtr>(&um28Detour), &gUm28Orig},
                                       std::tuple{0x130 / 8, reinterpret_cast<ll::memory::FuncPtr>(&um130Detour), &gUm130Orig}}) {
        auto slot = vtable + index;
        *orig     = *slot;
        ll::memory::modify(slot, sizeof(*slot), [&] { *slot = detour; });
        note("users: hooked user manager +0x{:X} (rva {:X})", index * 8, reinterpret_cast<uintptr_t>(*orig) - gameBase());
    }
}

// Research: how player 1 and a split-screen player enter the world (auth type and game server token), to give a slot
// account's player its own token later. Only the token's start and length are logged.
static std::string tokenShape(std::string const& t) { return fmt::format("{} chars, starts '{}'", t.size(), t.substr(0, 14)); }
// ClientInstance's "enter the world" (rva 659CA50 in 1.26.60: this, authType, RawGameServerToken&&), for player 1 and
// for split-screen players alike.
// The world finds a player's character by its ids in order (account, ..., "SelfSignedId") and links a new account to
// the character of its SelfSignedId. A split-screen player's SelfSignedId is that of its split-screen slot (the
// "leguuid" of the game's own token for it), so an account that joined on slot 1 got saved local player 1's
// character. The world-side id walk (rva 10959C0 in 1.26.60: PlayerStorageIds const&, callback) gets, for an account
// with a split-screen slot's SelfSignedId, one made from its account id instead (stable across sessions).
static std::mutex            gSelfIdLock;
static std::set<std::string> gSlotSelfIds; // the SelfSignedIds of the split-screen slots seen so far
static ll::memory::FuncPtr   gIdWalkOrig = nullptr;
// PlayerStorageIds: MsaId, GuestId, PlatformId, PlatformOnlineId, PlatformOfflineId, SelfSignedId, RandomClientId.
struct StorageIds {
    std::string id[7];
};
static void idWalkDetour(StorageIds const* ids, void* callback) {
    auto orig = reinterpret_cast<void (*)(StorageIds const*, void*)>(gIdWalkOrig);
    if (!ids || ids->id[0].empty()) return orig(ids, callback);
    {
        std::lock_guard lock(gSelfIdLock);
        if (!gSlotSelfIds.contains(ids->id[5])) return orig(ids, callback);
    }
    StorageIds own = *ids;
    uint64_t   h   = 14695981039346656037ull;
    for (unsigned char ch : ids->id[0]) h = (h ^ ch) * 1099511628211ull;
    own.id[5] = fmt::format("{:08x}-5eed-4{:03x}-8{:03x}-{:012x}", uint32_t(h >> 32), uint32_t(h >> 20) & 0xFFF, uint32_t(h >> 8) & 0xFFF,
                            (h & 0xFFFFFFFFFFFFull) ^ 0x5011173c4ee5ull);
    note("account: the world looks up account {} with SelfSignedId {} instead of the split-screen slot's {}", ids->id[0], own.id[5],
         ids->id[5]);
    orig(&own, callback);
}
static ll::memory::FuncPtr gStartWorldOrig = nullptr;
// The gamertag each split-screen player (sub id) entered the world with, when it plays as its own account.
static std::mutex                 gSubNameLock;
static std::map<int, std::string> gSubName;
static void startWorldDetour(ClientInstance* self, PlayerAuthenticationType authType, RawGameServerToken* token) {
    note("login: player {} enters with auth type {} and token {}", self ? int(self->getClientSubId()) + 1 : 0, int(authType),
         token ? tokenShape(token->mValue) : std::string("none"));
    if (token) { // research: the token's claims (its middle, base64url JSON), without the signature
        auto claims = [](std::string const& t) {
            auto        a1 = t.find('.'), a2 = a1 == std::string::npos ? a1 : t.find('.', a1 + 1);
            std::string json;
            if (a2 == std::string::npos) return json;
            int val = 0, bits = -8;
            for (char ch : t.substr(a1 + 1, a2 - a1 - 1)) {
                int v = ch >= 'A' && ch <= 'Z' ? ch - 'A' : ch >= 'a' && ch <= 'z' ? ch - 'a' + 26 : ch >= '0' && ch <= '9' ? ch - '0' + 52
                      : ch == '-' || ch == '+' ? 62 : ch == '_' || ch == '/' ? 63 : -1;
                if (v < 0) continue;
                val = (val << 6) + v, bits += 6;
                if (bits >= 0) json += char((val >> bits) & 0xFF), bits -= 8;
            }
            return json;
        };
        if (auto json = claims(token->mValue); !json.empty()) {
            note("login: token claims {}", json);
            if (auto legacy = account::own::jstr(json, "leguuid"); !legacy.empty()) {
                std::lock_guard lock(gSelfIdLock);
                gSlotSelfIds.insert(legacy);
            }
            std::shared_ptr<account::own::SlotAccount> slot;
            if (self) {
                std::lock_guard lock(account::own::gSlotSubLock);
                if (auto it = account::own::gSlotForController.find(self->getControllerId()); it != account::own::gSlotForController.end())
                    slot = it->second;
            }
            if (slot) {
                auto key = account::own::jstr(json, "cpk");
                auto own = key.empty() ? std::string{} : account::own::slotMultiplayerToken(slot, key);
                if (!own.empty()) {
                    auto mine = claims(own);
                    note("login: player {} enters as {}, claims {}", int(self->getClientSubId()) + 1, slot->gamertag, mine);
                    // The world drops the whole connection (ClientDisconnection-90 / "Block") for a token used within the
                    // second it was issued in: wait until a full second has passed since its "iat".
                    if (auto at = mine.find("\"iat\":"); at != std::string::npos) {
                        auto issued = std::chrono::system_clock::time_point(std::chrono::seconds(std::strtoll(mine.c_str() + at + 6, nullptr, 10)));
                        auto ready  = issued + std::chrono::milliseconds(1500);
                        if (auto now = std::chrono::system_clock::now(); now < ready && ready - now < std::chrono::seconds(5))
                            std::this_thread::sleep_for(ready - now);
                    }
                    token->mValue = own;
                    nameLocalPlayer(self->getControllerId(), slot->gamertag, 0);
                }
            }
        }
    }
    reinterpret_cast<void (*)(ClientInstance*, PlayerAuthenticationType, RawGameServerToken*)>(gStartWorldOrig)(self, authType, token);
}

// The client's own copy of a signed-in player keeps the stand-in's name ("SnakyWarrior (1)", shown in the corner of
// its part of the screen): it gets the account's gamertag once it exists.
static void nameLocalPlayer(int controller, std::string gamertag, int tries) {
    ll::thread::ClientThreadExecutor::getDefault().executeAfter(
        [=] {
            auto c = ll::service::getClientInstance();
            if (!c) return;
            for (auto& [sub, client] : c->getMinecraftGame().getClientInstanceMap())
                if (client && client->getControllerId() == controller && client->getLocalPlayer()) {
                    auto* player = client->getLocalPlayer();
                    note("account: player {} is called '{}' / tag '{}' here: renamed {}", int(sub) + 1, player->getRealName(),
                         player->getNameTag(), gamertag);
                    player->setName(gamertag);
                    player->setNameTag(gamertag);
                    return;
                }
            if (tries < 40) nameLocalPlayer(controller, gamertag, tries + 1);
        },
        std::chrono::milliseconds(500)
    );
}

// The game names split-screen players after player 1 (rva 4EFD20 in 1.26.60: out, gamertag, sub id 1-3 -> "SnakyWarrior (1)",
// the gamertag cut to 12 characters): a controller signed in with its own account gets that account's gamertag.
static ll::memory::FuncPtr gLocalNameOrig = nullptr;
static void* localNameDetour(void* out, void* name, uint64_t sub, uint64_t d) {
    auto r = reinterpret_cast<void* (*)(void*, void*, uint64_t, uint64_t)>(gLocalNameOrig)(out, name, sub, d);
    if (uint8_t(sub) >= 1 && uint8_t(sub) <= 3) {
        std::lock_guard lock(gSubNameLock);
        if (auto it = gSubName.find(int(uint8_t(sub))); it != gSubName.end()) *static_cast<std::string*>(out) = it->second;
    }
    return r;
}

// research: the persona repository keeps split-screen players' appearances (splitscreen_appearance.json) by xuid,
// else by split-screen id (1.26.60: PersonaRepository vtable +0x190 createSplitscreenUser, +0x198 getSplitscreenAppearance).
static ll::memory::FuncPtr gSplitUserOrig = nullptr, gSplitLookOrig = nullptr;
static void splitUserDetour(void* self, std::string* xuid, int id, void* json) {
    note("persona: createSplitscreenUser xuid '{}' id {} (from rva {:X})", xuid ? *xuid : "", id,
         uintptr_t(_ReturnAddress()) - gameBase());
    reinterpret_cast<void (*)(void*, std::string*, int, void*)>(gSplitUserOrig)(self, xuid, id, json);
}
static void* splitLookDetour(void* self, void* out, std::string const* xuid, int id) {
    // A controller signed in with its own account wears that account's Dressing Room look (the game asks by
    // controller, xuid empty, and would give the local split-screen player's look). 25C5DB0 is
    // PersonaRepository::_createAppearanceFromJson (this, out, appearance array).
    if (auto account = account::own::accountOfController(id); account && !account->appearance.empty()) {
        Json::Value  look;
        Json::Reader reader;
        if (reader.parse(account->appearance, look, false)) {
            note("persona: controller {} wears the look of {}", id, account->gamertag);
            return reinterpret_cast<void* (*)(void*, void*, Json::Value const*)>(gameBase() + 0x25C5DB0)(self, out, &look);
        }
        note("persona: the look of {} could not be read", account->gamertag);
    }
    note("persona: getSplitscreenAppearance xuid '{}' controller {} (from rva {:X})", xuid ? *xuid : "", id,
         uintptr_t(_ReturnAddress()) - gameBase());
    return reinterpret_cast<void* (*)(void*, void*, std::string const*, int)>(gSplitLookOrig)(self, out, xuid, id);
}

// research: the persona character collection makes a character per (profile type, PlayFab id) (1.26.60 rva 69F3090:
// this, type, std::string const& playFabId -> PersonaCharacter&): whose characters the Dressing Room of player 2 uses.
static ll::memory::FuncPtr gAddCharacterOrig = nullptr;
static void* addCharacterDetour(void* self, int type, std::string const* pfid) {
    note("persona: character of type {} for PlayFab id '{}' (from rva {:X})", type & 0xFF, pfid ? *pfid : "", uintptr_t(_ReturnAddress()) - gameBase());
    return reinterpret_cast<void* (*)(void*, int, std::string const*)>(gAddCharacterOrig)(self, type, pfid);
}

// research: who makes a persona for an empty PlayFab id (PersonaRepository vtable +0x100, 1.26.60 rva 25C4670:
// this, out, profile type, appearance, std::string const& playFabId, callback).
static ll::memory::FuncPtr gCreatePersonaOrig = nullptr, gPersonaOnUserOrig = nullptr;
static std::string callers() { // research: the game's return addresses on this thread's stack
    void* frames[24];
    auto  n   = RtlCaptureStackBackTrace(1, 24, frames, nullptr);
    auto  out = std::string{};
    for (USHORT i = 0; i < n; ++i) {
        auto a = uintptr_t(frames[i]);
        if (a > gameBase() && a < gameBase() + 0x20000000) out += fmt::format(" {:X}", a - gameBase());
    }
    return out;
}
// research: PersonaRepository vtable +0xE8 (1.26.60 rva 25C3400): createPersonaOnUser, same arguments.
static void* personaOnUserDetour(void* self, void* out, int type, void* look, std::string const* pfid, void* callback) {
    if ((type & 0xFF) == 10 && pfid && !pfid->empty()) account::own::setDressingOwner(*pfid); // the Dressing Room's editing copies
    note("persona: createPersonaOnUser type {} PlayFab id '{}' from{}", type & 0xFF, pfid ? *pfid : "", callers());
    return reinterpret_cast<void* (*)(void*, void*, int, void*, std::string const*, void*)>(gPersonaOnUserOrig)(self, out, type, look, pfid, callback);
}
// research: who reads the purchases (inventory). 1.26.60 rva 153BD40 (vtable slot 10: this, std::string* out) makes
// the address of GET /api/v1.0/player/inventory.
static ll::memory::FuncPtr gInventoryUrlOrig = nullptr;
static std::string* inventoryUrlDetour(void* self, std::string* out) {
    note("purchases: inventory address asked by {} from{}", self, callers());
    return reinterpret_cast<std::string* (*)(void*, std::string*)>(gInventoryUrlOrig)(self, out);
}
// research: the steps that start the inventory (1.26.60 rva 636AC20) and Minecoins (6359590) requests:
// (a, b, std::string* moved in).
static ll::memory::FuncPtr gInventoryStepOrig = nullptr, gBalanceStepOrig = nullptr;
static void* inventoryStepDetour(void* a, void* b, std::string* text) {
    note("purchases: inventory step {} {} text length {} starts '{}' from{}", a, b, text ? text->size() : 0,
         text ? text->substr(0, 7) : "", callers());
    return reinterpret_cast<void* (*)(void*, void*, std::string*)>(gInventoryStepOrig)(a, b, text);
}
// research: EntitlementRefresher::refreshEntitlements (1.26.60 rva 6343880, vtable +0x8): (this, Async* out,
// shared_ptr<ISessionAuthService const>, SharedAsync<Url>, std::string const&).
static ll::memory::FuncPtr gRefreshEntOrig = nullptr;
static void* refreshEntDetour(void* self, void* out, void* auth, void* url, std::string const* text) {
    note("purchases: refreshEntitlements {} version '{}' from{}", self, text ? *text : "", callers());
    static std::string const whole;
    if (account::own::gFullFetch.exchange(false)) text = &whole;
    return reinterpret_cast<void* (*)(void*, void*, void*, void*, std::string const*)>(gRefreshEntOrig)(self, out, auth, url, text);
}
static void* balanceStepDetour(void* a, void* b, std::string* text) {
    note("purchases: Minecoins step {} {} text length {} starts '{}' from{}", a, b, text ? text->size() : 0,
         text ? text->substr(0, 7) : "", callers());
    return reinterpret_cast<void* (*)(void*, void*, std::string*)>(gBalanceStepOrig)(a, b, text);
}
static void* createPersonaDetour(void* self, void* out, int type, void* look, std::string const* pfid, void* callback) {
    if (!pfid || !pfid->empty()) note("persona: createPersona type {} PlayFab id '{}' from{}", type & 0xFF, pfid ? *pfid : "", callers());
    return reinterpret_cast<void* (*)(void*, void*, int, void*, std::string const*, void*)>(gCreatePersonaOrig)(self, out, type, look, pfid, callback);
}

// Every player's PersonaClient (Dressing Room profiles) asks PersonaClient::getPlayFabIdFromUser (1.26.60 rva 25ADCB0:
// this, std::string* out) for its PlayFab id, which is always the primary user's (player 1's). An account player's
// gets its account's, so the game loads and keeps that account's own profiles. PersonaClient +0x228 is its controller.
static ll::memory::FuncPtr gPlayFabIdOrig = nullptr;
static std::string* playFabIdDetour(void* self, std::string* out) {
    auto r          = reinterpret_cast<std::string* (*)(void*, std::string*)>(gPlayFabIdOrig)(self, out);
    int  controller = *reinterpret_cast<int const*>(reinterpret_cast<uintptr_t>(self) + 0x228);
    auto account    = account::own::accountOfController(controller);
    if (account && !account->pfid.empty() && !account->mcToken.empty()) *out = account->pfid;
    static std::mutex                   lock;
    static std::map<void*, std::string> seen;
    std::lock_guard                     guard(lock);
    if (auto& last = seen[self]; last != *out) {
        last = *out;
        note("persona: PersonaClient {} (controller {}) uses PlayFab id '{}' from{}", self, controller, *out, callers());
        if (account && *out == account->pfid) account::own::lendPersonaAuth(account->mcToken);
    }
    return r;
}

// A split-screen player's PersonaClient starts with only its split-screen look (1.26.60 rva 25AC1C0, this); player 1's
// loads its 5 Dressing Room profiles from the persona service (PersonaClient::_runSync, rva 25ACEE0: this, source;
// 2 = Service). An account player's does the same, with its account's PlayFab id and sign-in (see playFabIdDetour).
static ll::memory::FuncPtr gPersonaInitOrig = nullptr;
static void* personaInitDetour(void* self, void* a, void* b, void* c) {
    auto r          = reinterpret_cast<void* (*)(void*, void*, void*, void*)>(gPersonaInitOrig)(self, a, b, c);
    int  controller = *reinterpret_cast<int const*>(reinterpret_cast<uintptr_t>(self) + 0x228);
    if (auto account = account::own::accountOfController(controller); account && !account->pfid.empty() && !account->mcToken.empty()) {
        note("persona: controller {} loads the Dressing Room profiles of {}", controller, account->gamertag);
        account::own::lendPersonaAuth(account->mcToken);
        reinterpret_cast<void (*)(void*, int)>(gameBase() + 0x25ACEE0)(self, 2);
    }
    return r;
}

// PersonaClient::savePersona (1.26.60 rva 25BB3F0, PersonaClient vtable slot 6: this, character handle) saves a
// Dressing Room change to the persona service as "the signed-in user": an account player's save goes with its sign-in.
static ll::memory::FuncPtr gSavePersonaOrig = nullptr;
static void savePersonaDetour(void* self, void* handle) {
    int controller = *reinterpret_cast<int const*>(reinterpret_cast<uintptr_t>(self) + 0x228);
    if (auto account = account::own::accountOfController(controller); account && !account->mcToken.empty()) {
        note("persona: controller {} saves a Dressing Room change of {}", controller, account->gamertag);
        account::own::lendPersonaAuth(account->mcToken);
    } else note("persona: controller {} saves a Dressing Room change", controller);
    reinterpret_cast<void (*)(void*, void*)>(gSavePersonaOrig)(self, handle);
}

// "Login with Xbox" in the player picker: this controller's own Microsoft account, through the mod's own browser
// window (never the Windows account picker, never the Xbox app) - its own real gamertag and, where the game asks,
// its own real Realms/friends tokens, kept entirely apart from the main account. Its handle is not a real GDK one
// (see account::own::SlotAccount): every XUser function the game might call on it is covered there.
static void signInController(SubClientId owner, int controller, int saved, bool wasPlaying) {
    if (auto c = ll::service::getClientInstance()) traceUserManager(c->getMinecraftGame());
    // When this does not end in a sign-in (e.g. the window was closed): a player who was playing on this controller
    // (and left for it) comes back as themselves; a controller that was only joining stays out and can ask again.
    auto rejoin = [owner, controller, wasPlaying] {
        if (wasPlaying) return rejoinAs(owner, controller, int(owner));
        note("account: no sign-in for controller {}: nobody joins", controller);
        gJoiningPad.erase(padOfController(controller));
    };
    if (!account::own::gSlotSafetyReady) {
        note("account: a split-screen player's own account is not available right now");
        return rejoin();
    }
    auto signIn = [saved](std::function<void(uint64_t, std::string, std::string)> done) {
        auto all = account::own::savedSlots();
        if (saved >= 0 && saved < int(all.size())) account::own::signInSaved(all[saved], std::move(done));
        else account::own::signInForSlot(std::move(done));
    };
    signIn([owner, controller, rejoin](uint64_t xuid, std::string gamertag, std::string userToken) {
        // Its Minecraft services session (and Dressing Room look) before the player rejoins, which builds its skin.
        auto early = std::make_shared<account::own::SlotAccount>();
        early->xuid      = xuid;
        early->gamertag  = gamertag;
        early->userToken = userToken;
        if (!gamertag.empty()) account::own::slotMinecraftSession(early);
        ll::thread::ClientThreadExecutor::getDefault().execute([owner, controller, gamertag, rejoin, early] {
            if (gamertag.empty()) {
                note("account: no account was signed in for this player");
                return rejoin();
            }
            auto  handler = controllerHandler();
            void* device  = nullptr;
            if (handler && gLastConnect.context) {
                std::lock_guard lock(*handler->mPlayerInputsLock);
                auto&           inputs = *handler->mPlayerInputs;
                if (inputs.contains(controller) && !gamepadsOf(inputs.at(controller)).empty()) {
                    device = gamepadsOf(inputs.at(controller)).front();
                    (void)inputs.at(controller).mGamepadSupport.release(); // the device looks new to the game again
                    inputs.at(controller).mConnectionState = PlayerInputConnectionState::Disconnected;
                }
            }
            if (!device) {
                note("account: controller {} is not connected any more: the sign-in is dropped", controller);
                return rejoin();
            }
            auto slot = early;
            // A real duplicate of the game's own user handle: a genuine handle the Game Runtime and the Xbox services
            // accept (an invented one made the game drop the new player), with a pointer value of its own that the hooks
            // map to this account.
            void* handle = nullptr;
            if (auto real = account::own::gRealHandle.load(); real && account::own::gDupOrig)
                reinterpret_cast<account::own::Fn4>(account::own::gDupOrig)(reinterpret_cast<uint64_t>(real), reinterpret_cast<uint64_t>(&handle), 0, 0);
            note("account: the slot account gets the duplicate handle {} (the game's own is {})", handle, account::own::gRealHandle.load());
            if (!handle || handle == account::own::gRealHandle.load()) handle = reinterpret_cast<void*>(account::own::gNextSlotHandle.fetch_add(2));
            {
                std::lock_guard lock(account::own::gSlotLock);
                account::own::gSlots[handle] = slot;
            }
            note("account: controller {} reconnects as {} ({})", controller, gamertag, slot->xuid);
            // The game hands a connecting controller to the first slot with a user and no controller (player 1's when
            // it plays on keyboard): hide the other slots' users during the reconnect, as newPlayerFor does.
            std::vector<std::pair<void**, void*>> hidden;
            {
                std::lock_guard lock(*handler->mPlayerInputsLock);
                for (auto& [id, input] : *handler->mPlayerInputs) {
                    auto u = reinterpret_cast<void**>(&input.mMappedUser);
                    if (id != controller && *u) hidden.emplace_back(u, *u), *u = nullptr;
                }
            }
            tUserForDevice = handle;
            gDeviceCallback(gLastConnect.token, gLastConnect.context, device, gLastConnect.time, 1, 0);
            tUserForDevice = nullptr;
            {
                std::lock_guard lock(*handler->mPlayerInputsLock);
                for (auto& [u, value] : hidden) *u = value;
            }
            note("account: slot account handle {} for controller {}", handle, controller);
            if (auto c = ll::service::getClientInstance()) dumpPlayers(c->getMinecraftGame());
            ll::thread::ClientThreadExecutor::getDefault().executeAfter(
                [] {
                    if (auto c = ll::service::getClientInstance()) dumpPlayers(c->getMinecraftGame());
                },
                std::chrono::seconds(4)
            );
            // The game reads a local player's identity only once, when it is created: the stand-in already has the old
            // identity baked in, so it leaves and rejoins (as on a real Xbox, signing in happens before the player
            // appears), now picking up the just-connected account.
            ll::thread::ClientThreadExecutor::getDefault().executeAfter(
                [owner, controller, device, account = slot] {
                    int slot = slotOfDevice(device); // where the game put the controller now
                    note("account: the signed-in controller is in slot {} (was {})", slot, controller);
                    if (slot < 0) slot = controller;
                    {
                        std::lock_guard lock(account::own::gSlotSubLock);
                        account::own::gSlotForController[slot] = account;
                    }
                    auto c = ll::service::getClientInstance();
                    if (!c) return;
                    allowJoinFor(c->getMinecraftGame(), slot);
                    int sub = accountSub(c->getMinecraftGame().getClientInstanceMap(), owner);
                    rejoinAs(owner, slot, sub < 0 ? int(owner) : sub);
                },
                std::chrono::milliseconds(800)
            );
        });
    });
}

// Menu texts come from resource_packs/SplitScreenUI/texts/<language>.lang, in the game's language.
static std::string tr(std::string const& key, std::vector<std::string> const& params) {
    auto& i18n = getI18n();
    return i18n.get(key, params, i18n.getCurrentLanguage().get());
}

// Player 1 goes back to keyboard and mouse; the controller gets a slot of its own and waits for start to be pressed,
// then asks who it is for. The game's "connect your controller" screen for player 1 is closed again.
static void freeFirstPad(IMinecraftGame& game, void* pad) {
    note("controller taken from player 1");
    newPlayerFor(game, 0, pad);
    // the sticks and buttons it held stay pressed on player 1 otherwise (walking or turning by itself)
    auto release = [] {
        if (auto client = ll::service::getClientInstance(); client && client->getInput()) client->getInput()->releaseButtonsAndSticks();
    };
    release();
    // and once more after the game has read its last input from that controller
    ll::thread::ClientThreadExecutor::getDefault().executeAfter(release, std::chrono::milliseconds(150));
    ll::thread::ClientThreadExecutor::getDefault().executeAfter(
        [] {
            if (auto c = ll::service::getClientInstance())
                popIfTop(c->getMainSceneStack(), "gamepad_disconnected_screen");
        },
        std::chrono::milliseconds(300)
    );
}

// A player's own colour in the game (its locator bar and map marker), 0xRRGGBB; white when it has none.
static uint32_t playerColor(int sub) {
    if (auto player = serverPlayer(SubClientId(sub)))
        if (auto level = ll::service::getLevel()) {
            mce::Color c = level->getPlayerColor(*player);
            auto       b = [](float v) { return uint32_t(std::clamp(v, 0.f, 1.f) * 255 + 0.5f); };
            return b(c.r) << 16 | b(c.g) << 8 | b(c.b);
        }
    return 0xFFFFFF;
}


// The pause menu's "Split screen" button: layout, and removing players.
// Every player is in a pause menu: the world is stopped (alone, or all of them).
static bool everyonePaused() {
    auto client = ll::service::getClientInstance();
    if (!client) return false;
    for (auto& [sub, other] : client->getMinecraftGame().getClientInstanceMap())
        if (other && other->getTopScreenName().find("pause") == std::string::npos) return false;
    return true;
}

static void rejoinAs(SubClientId leaving, int controllerId, int sub, int tries);


static void joinAs(IMinecraftGame& game, int controllerId, int sub) {
    {   // a signed-in controller's player is shown as its account; any other player keeps the game's local name
        std::lock_guard lock(gSubNameLock);
        if (auto account = account::own::accountOfController(controllerId)) gSubName[sub] = account->gamertag;
        else gSubName.erase(sub);
    }
    allowJoinFor(game, controllerId); // the game only lets the controller it last allowed join (a signed-out one too)
    gWantedSub = sub;
    note("picker: controller {} joins as saved player {}", controllerId, sub);
    tOurJoin = true;
    game.addSubClientInstanceAndAssociateToUser(controllerId);
    tOurJoin = false;
    gWantedSub = -1;
}

// The sub id a signed-in account plays on: the highest free one (`leaving` counts as free), so the saved local players
// 1, 2, 3 keep their own as long as possible. -1 when all are taken.
static int accountSub(ClientMap const& clients, SubClientId leaving) {
    for (int sub = 3; sub >= 1; --sub)
        if (!clients.contains(SubClientId(sub)) || SubClientId(sub) == leaving) return sub;
    return -1;
}

// Player `leaving` leaves, then its controller joins again as saved player `sub`.
static void rejoinAs(SubClientId leaving, int controllerId, int sub, int tries) {
    auto client = ll::service::getClientInstance();
    if (!client) return;
    auto& game    = client->getMinecraftGame();
    auto  clients = game.getClientInstanceMap();
    if (tries == 0) quietFor(std::chrono::seconds(30)); // a swap is one player going on: no left/joined lines
    if (tries == 0 && clients.contains(leaving)) clients.at(leaving)->requestLeaveGameAsync();
    if (clients.contains(leaving) && tries < 40) { // wait up to 20 s for the player to be gone
        ll::thread::ClientThreadExecutor::getDefault().executeAfter(
            [=] { rejoinAs(leaving, controllerId, sub, tries + 1); },
            std::chrono::milliseconds(500)
        );
        return;
    }
    joinAs(game, controllerId, sub);
}

// Player 1's controller, or nullptr when player 1 plays with keyboard and mouse.
static void* firstPlayerPad() {
    auto handler = controllerHandler();
    if (!handler) return nullptr;
    std::lock_guard lock(*handler->mPlayerInputsLock);
    auto&           inputs = *handler->mPlayerInputs;
    if (!inputs.contains(0)) return nullptr;
    auto pads = gamepadsOf(inputs.at(0));
    return pads.empty() ? nullptr : pads.front();
}




// Controller `slot` joins as saved player `sub`.
static void joinFresh(IMinecraftGame& game, int slot, int sub) {
    // A player the game dropped as it joined can stay in the world without a screen; the world then turns away every
    // new player with its id (ServerIdConflict). It is sent away first.
    if (auto stale = serverPlayer(SubClientId(sub))) {
        // it has no client left to answer a disconnect, so it is removed the way a player who left is
        note("picker: player {} is still in the world without a screen: removed before joining", sub + 1);
        if (auto handler = ll::service::getServerNetworkHandler()) handler->_onPlayerLeft(static_cast<ServerPlayer*>(stale), true);
        ll::thread::ClientThreadExecutor::getDefault().executeAfter(
            [slot, sub] {
                if (auto c = ll::service::getClientInstance()) joinAs(c->getMinecraftGame(), slot, sub);
            },
            std::chrono::seconds(1)
        );
        return;
    }
    joinAs(game, slot, sub);
}

// ---- The mod's own menu (see Overlay.cpp), moved by one controller only ----
// The game knows a controller as a GameInput device in a controller slot; the mod reads its own GameInput pads. They
// are matched by GameInput's device id, else by vendor:product id, and then between identical controllers the one that
// last pressed Start or Home.
static std::array<std::atomic<int64_t>, pads::kMaxPads> gPadPressedAt{}; // pad -> when it last pressed Start or Home

static void* slotDevice(int controller) {
    auto handler = controllerHandler();
    if (!handler) return nullptr;
    std::lock_guard lock(*handler->mPlayerInputsLock);
    auto&           inputs = *handler->mPlayerInputs;
    if (!inputs.contains(controller)) return nullptr;
    auto pads = gamepadsOf(inputs.at(controller));
    return pads.empty() ? nullptr : pads.front();
}
static std::string slotDeviceName(int controller) {
    auto device = slotDevice(controller);
    return device ? deviceName(device) : std::string();
}
// GameInputDeviceInfo::deviceRootId of the game's device, at the offset the game's own code reads it.
static bool isDevice(void* device, pads::DeviceId const& id) {
    using GetInfo       = long (*)(void*, uint8_t const**);
    uint8_t const* info = nullptr;
    auto           fn   = reinterpret_cast<GetInfo>((*reinterpret_cast<void***>(device))[3]);
    return id != pads::DeviceId{} && fn(device, &info) >= 0 && info && std::memcmp(info + 0x3A, id.data(), id.size()) == 0;
}

static int padOfController(int controller) {
    auto device = slotDevice(controller);
    if (!device) return -1;
    auto all = pads::all();
    for (auto& pad : all)
        if (pad.connected && isDevice(device, pad.id)) return pad.index;
    auto name = deviceName(device);
    int  best = -1;
    for (auto& pad : all)
        if (pad.connected && fmt::format("{:04X}:{:04X}", pad.vid, pad.pid) == name
            && (best < 0 || gPadPressedAt[pad.index] > gPadPressedAt[best]))
            best = pad.index;
    return best;
}

// shortcut: without a device id, two identical controllers both match their first slot
static int controllerOfPad(pads::Pad const& pad) {
    auto handler = controllerHandler();
    if (!handler) return -1;
    auto            name   = fmt::format("{:04X}:{:04X}", pad.vid, pad.pid);
    int             byName = -1;
    std::lock_guard lock(*handler->mPlayerInputsLock);
    for (auto& [id, input] : *handler->mPlayerInputs)
        for (auto d : gamepadsOf(input)) {
            if (isDevice(d, pad.id)) return id;
            if (byName < 0 && deviceName(d) == name) byName = id;
        }
    return byName;
}

// The player on `controller` stands still while its menu is open (the game would also move it with the same buttons).
static void holdPlayer(int controller, bool hold) {
    if (auto client = ll::service::getClientInstance())
        for (auto& [sub, c] : client->getMinecraftGame().getClientInstanceMap())
            if (c && c->getControllerId() == controller) c->setDisableInput(hold);
}

static std::string packPicture(std::string const& name) { // a picture of the mod's resource pack, as a file
    return (MyMod::getInstance().getSelf().getModDir() / "resource_packs" / "SplitScreenUI" / (name + ".png")).string();
}

static void joinFresh(IMinecraftGame& game, int controller, int sub);

// Work for the game's main loop (IMinecraftGame::update), which runs every frame even while the world is paused, when
// the mod's executor tasks wait: what the controllers' thread asks for (menus open, picks), `delay` from now.
struct GameTask {
    std::chrono::steady_clock::time_point due;
    std::function<void()>                 run;
};
static std::mutex            gGameTasksLock;
static std::vector<GameTask> gGameTasks;
static void onGameThread(std::function<void()> task, std::chrono::milliseconds delay = {}) {
    std::lock_guard lock(gGameTasksLock);
    gGameTasks.push_back({std::chrono::steady_clock::now() + delay, std::move(task)});
}
static void gameUpdateDetour(void* self) {
    reinterpret_cast<void (*)(void*)>(gCfg["update"].origin)(self);
    // a join menu's 10 s are up. Not an executeAfter: that counts level ticks, which run once per player (5 s with two)
    overlay::closeExpired();
    std::vector<GameTask> tasks;
    {
        std::lock_guard lock(gGameTasksLock);
        auto now   = std::chrono::steady_clock::now();
        auto later = std::stable_partition(gGameTasks.begin(), gGameTasks.end(), [&](auto& task) { return task.due <= now; });
        tasks.assign(std::make_move_iterator(gGameTasks.begin()), std::make_move_iterator(later));
        gGameTasks.erase(gGameTasks.begin(), later);
    }
    for (auto& task : tasks) task.run();
}

enum class MenuAct { Nothing, Swap, Kick, FreePad, Join, Account, LoginXbox, TakeOver, Screens, UiSmaller, UiBigger };
struct MenuItem {
    MenuAct act = MenuAct::Nothing, square = MenuAct::Nothing;
    int     value = -1;
};
static void runPick(int controller, int pad, int who, MenuItem item, MenuAct act, int t, int r);

// The Split screen menu of the player on `controller` (`who`), or, with `who` -1, the menu of a controller that is
// not playing yet: who it plays as. Tabs: Players and Settings.
static void openPlayersMenu(int controller, int pad, int who, int tab, int focus, bool focusSquare) {
    auto client = ll::service::getClientInstance();
    if (!client || overlay::isOpen(pad)) return;
    auto& game     = client->getMinecraftGame();
    auto  clients  = game.getClientInstanceMap();
    if (who < 0 && account::own::controllerSignedIn(controller)) { // it is asked again, its account first in the list
        account::own::signOutController(controller);
        note("menu: controller {} played as an account: it is asked again", controller);
    }
    std::set<int> withPad;
    bool          firstHasPad = false;
    if (auto handler = controllerHandler()) {
        std::lock_guard lock(*handler->mPlayerInputsLock);
        for (auto& [id, input] : *handler->mPlayerInputs)
            if (!gamepadsOf(input).empty()) withPad.insert(id), firstHasPad |= id == 0;
    }
    using Act  = MenuAct;
    using Item = MenuItem;
    using Row = overlay::Row;
    overlay::Menu     menu;
    std::vector<Item> items[2];
    menu.title = tr("splitscreen.title.menu");
    // a controller joining gets only the players (and 10 s to choose); a player its Players and Settings tabs
    menu.tabs  = {{tr("splitscreen.header.players"), {}}, {tr("splitscreen.header.settings"), {}}};
    // as large as the game's own interface with the whole window (split screen makes each player's smaller)
    if (auto it = clients.find(SubClientId(std::max(who, 0))); it != clients.end() && it->second)
        if (auto gui = it->second->getGuiData().get(); gui && float(gui->mGuiScale) > 0)
            menu.scale = std::max(float(gui->mGuiScale), gWholeGuiScale); // the whole window's size: the overlay shrinks it if it cannot fit
    if (who >= 0) { // on that player's own part of the screen
        playerArea(clients, who, menu.area);
        gPlayerMenu[pad] = who;
    } else {
        menu.title    = tr("splitscreen.title.choose");
        menu.closesAt = (std::chrono::steady_clock::now() + std::chrono::seconds(10)).time_since_epoch().count();
    }
    menu.tab   = tab;
    menu.focus = focus;
    menu.focusSquare = focusSquare;
    auto add   = [&](int t, Row row, Item item) {
        menu.tabs[t].rows.push_back(std::move(row));
        items[t].push_back(item);
    };
    auto accountOf = [&](int sub) {
        auto it = clients.find(SubClientId(sub));
        return it != clients.end() && it->second ? account::own::accountOfController(it->second->getControllerId()) : nullptr;
    };
    if (who < 0) add(0, {.kind = Row::Kind::Primary, .text = tr("splitscreen.loginXbox")}, {MenuAct::LoginXbox});
    auto addPlaying = [&](int sub) {
        auto it = clients.find(SubClientId(sub));
        if (it == clients.end() || !it->second) return;
        int  other  = it->second->getControllerId();
        bool hasPad = withPad.contains(other);
        Row  row{.kind = Row::Kind::Player, .text = localName(clients, sub), .you = sub == who};
        // their marker in their own colour, as on the map (this player) or the locator bar (the others)
        row.icon     = packPicture(sub == who ? "textures/splitscreen/arrow" : "textures/splitscreen/dot");
        row.iconTint = playerColor(sub);
        if (sub != 0 && !hasPad) { // only a player waiting for a controller gets a tag (player 1 may use keyboard and mouse)
            row.tag      = tr("splitscreen.tag.noController");
            row.tagColor = 0xFFE866;
        }
        Item item;
        if (who >= 0) {
            item.act = sub == who ? Act::Nothing : Act::Swap;
            if (sub != 0) row.square = "data/gui/dist/hbui/assets/Close-5979125403a29b489ba1.png", item.square = Act::Kick;
            else if (firstHasPad) row.square = packPicture("textures/splitscreen/pad"), item.square = Act::FreePad;
        } else item.act = Act::TakeOver; // the joining controller plays them; their own controller (if any) is free again
        item.value = sub;
        add(0, row, item);
    };
    auto addNotPlaying = [&](Act act, int value, std::string const& name) {
        add(0,
            {.kind     = Row::Kind::Player,
             .text     = name,
             .icon     = "data/gui/dist/hbui/assets/no-player-profile-d13a75350a6a889e7e8b.png"}, // Ore UI's empty player
            {act, Act::Nothing, value});
    };
    // player 1, the Microsoft accounts (playing, then the ones this PC remembers), then the saved local players
    addPlaying(0);
    for (int sub = 1; sub <= 3; ++sub)
        if (accountOf(sub)) addPlaying(sub);
    if (who != 0) {
        std::set<std::string> playing;
        for (int sub = 1; sub <= 3; ++sub)
            if (auto account = accountOf(sub)) playing.insert(account->gamertag);
        auto saved = account::own::savedSlots();
        for (int i = 0; i < int(saved.size()); ++i)
            if (!playing.contains(saved[i].gamertag)) addNotPlaying(Act::Account, i, saved[i].gamertag);
    }
    for (int sub = 1; sub <= 3; ++sub) {
        bool here = clients.contains(SubClientId(sub)) && clients.at(SubClientId(sub));
        if (here && !accountOf(sub)) addPlaying(sub);
        else if (who != 0 && (!here || sub == who)) addNotPlaying(Act::Join, sub, localName(clients, sub, true));
    }
    add(1, {.kind = Row::Kind::Header, .text = tr("splitscreen.header.layout")}, {});
    if (who >= 0 && std::popcount(unsigned(gPresent.load())) >= 2) // where on the window this player is
        add(1, {.kind = Row::Kind::Button, .text = tr("splitscreen.layout.screen")}, {Act::Screens});
    if (who >= 0) { // how big this player's interface is while several play
        add(1, {.kind = Row::Kind::Header, .text = tr("splitscreen.header.uisize")}, {});
        for (int menus = 0; menus < 2; ++menus) {
            int now = gUiBigger[menus][who];
            add(1, {.kind = Row::Kind::Stepper, .text = tr(menus ? "splitscreen.uisize.menus" : "splitscreen.uisize.hud"), .tag = now ? fmt::format("+{}", now) : "0"},
                {Act::UiSmaller, Act::UiBigger, menus});
        }
    }
    if (who >= 0)
        for (int t = 0; t < 2; ++t) add(t, {.kind = Row::Kind::Primary, .text = tr("splitscreen.done")}, {});
    else menu.tabs.pop_back(), items[1].clear();

    note("menu: controller {} (XInput pad {}) opens the menu{}", controller, pad, who < 0 ? " to join" : fmt::format(" of player {}", who + 1));
    holdPlayer(controller, true);
    overlay::open(pad, std::move(menu), [=](int t, int r, bool square) {
        onGameThread([=] {
            // the player moves again a moment later, so the button that closed the menu does not reach the game
            onGameThread(
                [controller, pad] {
                    if (!overlay::isOpen(pad)) holdPlayer(controller, false);
                },
                std::chrono::milliseconds(300)
            );
            if (t < 0 || r < 0 || r >= int(items[t].size())) return;
            auto item = items[t][r];
            auto act  = square ? item.square : item.act;
            // The world must run for a player to join: as when a player joins from another device, it runs on with
            // the pause menu still open (with two players a pause menu does not stop the world).
            if (who < 0 && everyonePaused() && act != Act::Nothing)
                if (auto c = ll::service::getClientInstance()) {
                    note("menu: the world is paused: it runs on for the joining player");
                    for (auto& [sub, other] : c->getMinecraftGame().getClientInstanceMap())
                        if (other) other->requestInGamePause(false);
                }
            runPick(controller, pad, who, item, act, t, r);
        });
    });
}

// The screen picker of player `who` (Settings, "Choose your screen"): the window's four quarters with the players'
// parts. The d-pad picks a quarter and A takes it (see takeQuarter). With fewer than four players X switches to the
// halves: A takes one and moves whoever is there (see takeHalf); X again: back. Then (or with B) the player's menu is back.
static void openScreenPicker(int controller, int pad, int who, int row) {
    auto client = ll::service::getClientInstance();
    if (!client || who < 0 || overlay::isOpen(pad)) return;
    auto clients = client->getMinecraftGame().getClientInstanceMap();
    int  present = gPresent, n = std::popcount(unsigned(present));
    if (n < 2 || !(present >> who & 1)) return openPlayersMenu(controller, pad, who, 1, row);
    int now[4];
    resolveCells(present, now);
    std::vector<std::array<int, 4>> choices;
    overlay::Menu                   menu;
    menu.title = tr("splitscreen.title.screen");
    auto add   = [&](int (&cells)[4], int group) {
        std::vector<overlay::Box> boxes;
        for (int sub = 0; sub < 4; ++sub)
            if (cells[sub]) {
                Part p = partOf(cells[sub]);
                boxes.push_back({p.x, p.y, p.w, p.h, sub + 1, packPicture("textures/splitscreen/arrow"), playerColor(sub), sub == who});
            }
        menu.screens.push_back(std::move(boxes));
        menu.groups.push_back(group);
        choices.push_back({cells[0], cells[1], cells[2], cells[3]});
    };
    int mine = now[who];
    for (int q = 0; q < 4; ++q) { // group 0: a quarter
        int cells[4]{now[0], now[1], now[2], now[3]};
        takeQuarter(cells, who, q);
        if (q == std::countr_zero(unsigned(mine))) menu.screen = int(choices.size());
        if (cells[who] == mine) menu.start = int(choices.size()); // already there
        add(cells, 0);
    }
    if (n < 4) { // group 1: a half
        int side = currentSide(); // the half shown first: this player's, else one with its quarter
        for (int s = 0; s < 4; ++s)
            if (kHalves[s] == mine || ((kHalves[s] & mine) && (s & 2) == (side & 2) && std::popcount(unsigned(mine)) == 1)) side = s;
        for (int s = 0; s < 4; ++s) {
            int cells[4]{now[0], now[1], now[2], now[3]};
            takeHalf(cells, who, kHalves[s]);
            if (s == side) menu.otherScreen = int(choices.size());
            if (kHalves[s] == mine) menu.start = int(choices.size());
            add(cells, 1);
        }
        menu.xLabel = tr("splitscreen.screen.big");
    }
    if (auto it = clients.find(SubClientId(who)); it != clients.end() && it->second)
        if (auto gui = it->second->getGuiData().get(); gui && float(gui->mGuiScale) > 0)
            menu.scale = std::max(float(gui->mGuiScale), gWholeGuiScale);
    playerArea(clients, who, menu.area);
    gPlayerMenu[pad] = who;
    holdPlayer(controller, true);
    overlay::open(pad, std::move(menu), [=](int t, int c, bool) {
        onGameThread([=] {
            onGameThread(
                [controller, pad] {
                    if (!overlay::isOpen(pad)) holdPlayer(controller, false);
                },
                std::chrono::milliseconds(300)
            );
            if (t == 0 && c >= 0 && c < int(choices.size())) {
                for (int i = 0; i < 4; ++i) gCellsOf[i] = choices[c][i];
                gResize = true;
                note("menu: player {} picked cells {} {} {} {} ({} players)", who + 1, choices[c][0], choices[c][1], choices[c][2], choices[c][3], n);
            }
            openPlayersMenu(controller, pad, who, 1, row);
        });
    });
}

// What a pick in the menu does (see openPlayersMenu).
static void runPick(int controller, int pad, int who, MenuItem item, MenuAct act, int t, int r) {
    using Act = MenuAct;
    {
            auto c    = ll::service::getClientInstance();
            if (!c) return;
            auto& game    = c->getMinecraftGame();
            auto  clients = game.getClientInstanceMap();
            auto  mine    = clients.find(SubClientId(who));
            int   freeSub = 1;
            while (freeSub <= 3 && clients.contains(SubClientId(freeSub))) ++freeSub;
            note("menu: controller {} picked {} {}", controller, int(act), item.value);
            // its player is on the way (an account takes a while): Start does not ask again meanwhile
            if (who < 0 && (act == Act::Join || act == Act::Account || act == Act::LoginXbox))
                gJoiningPad[pad] = std::chrono::steady_clock::now();
            switch (act) {
            case Act::Screens: return openScreenPicker(controller, pad, who, r);
            case Act::UiSmaller:
            case Act::UiBigger: {
                auto& setting = gUiBigger[item.value][who];
                setting       = std::clamp(setting + (act == Act::UiBigger ? 1 : -1), 0, kUiBiggest);
                account::setConfigInt(fmt::format("{}{}", kUiSizeKey[item.value], who + 1).c_str(), setting);
                if (auto it = clients.find(SubClientId(who)); it != clients.end() && it->second) resizeInterface(*it->second);
                return openPlayersMenu(controller, pad, who, 1, r, act == Act::UiBigger);
            }
            case Act::Swap: { // this controller plays as that player; theirs (if any) comes here
                auto it = clients.find(SubClientId(item.value));
                if (it == clients.end() || !it->second) return;
                bool theyHavePad = !slotDeviceName(it->second->getControllerId()).empty();
                moveController(game, controller, it->second->getControllerId());
                if (!theyHavePad && who != 0 && mine != clients.end() && mine->second) { // nothing comes back: it leaves
                    account::own::signOutController(controller);
                    mine->second->requestLeaveGameAsync();
                }
                return;
            }
            case Act::Kick:
                if (auto it = clients.find(SubClientId(item.value)); it != clients.end() && it->second) {
                    note("menu: player {} removed", item.value + 1);
                    it->second->requestLeaveGameAsync();
                }
                return;
            case Act::FreePad:
                if (auto first = firstPlayerPad()) freeFirstPad(game, first);
                return;
            case Act::TakeOver: // that player gets this controller; theirs goes to this one's slot, free to join again
                if (auto it = clients.find(SubClientId(item.value)); it != clients.end() && it->second)
                    moveController(game, controller, it->second->getControllerId());
                return;
            case Act::Join:
                if (who < 0) return joinFresh(game, controller, item.value);
                if (who > 0) {
                    account::own::signOutController(controller); // a local player now
                    rejoinAs(SubClientId(who), controller, item.value, 0);
                }
                return;
            case Act::Account:
            case Act::LoginXbox:
                if (who == 0 || (who < 0 && freeSub > 3)) return;
                quietFor(std::chrono::seconds(30));
                if (who > 0 && mine != clients.end() && mine->second) mine->second->requestLeaveGameAsync();
                return signInController(SubClientId(who > 0 ? who : freeSub), controller, act == Act::Account ? item.value : -1, who > 0);
            default: return;
            }
    }
}

// A controller asks to join (Start on the game's join prompt): its own menu asks who it plays as. A controller the mod
// cannot read (not a GameInput gamepad) cannot move a menu, so it does not join.
static void askToJoin(IMinecraftGame& game, int controller) {
    if (int pad = padOfController(controller); pad >= 0) {
        if (auto it = gJoiningPad.find(pad); it != gJoiningPad.end()) {
            if (std::chrono::steady_clock::now() - it->second < std::chrono::seconds(60))
                return note("menu: controller {} is still joining", controller);
            gJoiningPad.erase(it);
        }
        return openPlayersMenu(controller, pad, -1, 0, -1);
    }
    note("menu: controller {} is not one the mod can read: no menu", controller);
}

// Home: the menu of the player on that controller; on a controller that is not playing, the join menu (as Start).
// Held Select counts as Home (see Pads.cpp) only while playing: over the pause menu the game opens its Social screen with
// the same button, and the pause menu has a Split screen button anyway.
static void homePressed(pads::Pad pad) {
    int  controller = controllerOfPad(pad);
    auto client     = ll::service::getClientInstance();
    if (!client || !ll::service::getLevel()) return;
    if (controller < 0) return note("menu: Home on pad {} ({:04X}:{:04X}), which the game has no controller slot for", pad.index, pad.vid, pad.pid);
    for (auto& [sub, c] : client->getMinecraftGame().getClientInstanceMap())
        if (c && c->getControllerId() == controller) {
            if ((pad.buttons & pads::kView) && !c->getTopScreenName().starts_with("hud")) return;
            return openPlayersMenu(controller, pad.index, int(sub), 0, -1);
        }
    note("menu: Home on controller {}, which is not playing", controller);
    askToJoin(client->getMinecraftGame(), controller);
}

// Outside a world the game listens to player 1's controller only: any other one that is used becomes player 1's (that
// press only takes over). So whoever opens the world plays as player 1.
static void takeMenus(pads::Pad const& pad) {
    auto client = ll::service::getClientInstance();
    if (!client || ll::service::getLevel()) return;
    int from = controllerOfPad(pad), first = client->getControllerId();
    if (from < 0 || first < 0 || from == first) return;
    note("controller {} is used in the menus: it is player 1's now", from);
    moveController(client->getMinecraftGame(), from, first, false);
}

// IMinecraftGame::addSubClientInstanceAndAssociateToUser, as called by the game's join prompt.
static void joinRequestDetour(void* self, int controllerId) {
    auto original = reinterpret_cast<void (*)(void*, int)>(gCfg["addSubClientInstanceAndAssociateToUser"].origin);
    if (tOurJoin) return original(self, controllerId);
    if (!ll::service::getLevel()) {
        if (controllerId <= 0) return original(self, controllerId);
        note("controller {} asked to join before the world: asking in the world", controllerId);
        gAskLater.insert(controllerId);
        return;
    }
    askToJoin(*static_cast<IMinecraftGame*>(self), controllerId);
}

static void deviceCallbackDetour(uint64_t token, void* context, void* device, uint64_t time, uint32_t now, uint32_t before) {
    bool pad = device && gFindUser && asPureGamepad(device);
    note("device {}: status {:X} (was {:X}){}", device ? deviceName(device) : "?", now, before, pad ? ", gamepad" : "");
    // A connecting gamepad should fill the lowest empty player slot. The game only reuses a slot that has an Xbox user,
    // and the slots it made for players 2-4 have none (their user is hidden above), so it kept opening new slots until
    // it ran past the 4 controllers it supports and crashed. Lend player 1's user to the lowest empty slot meanwhile.
    auto       handler = static_cast<GameControllerHandler_GameCore*>(context);
    void**     lentTo  = nullptr;
    void**     hiddenFirst = nullptr;
    void*      user    = nullptr;
    bool const connecting = pad && handler && (now & 1) && !(before & 1); // GameInputDeviceConnected
    bool const chosen     = tUserForDevice != nullptr; // the controller belongs to a second account: no lending
    // The lock is only tried for a while: a game thread can hold it while it waits on GameInput, which waits on this
    // callback, and that froze the game. Without it the controller simply goes where the game puts it.
    auto tryLock = [&](std::unique_lock<std::remove_reference_t<decltype(*handler->mPlayerInputsLock)>>& lock) {
        for (int i = 0; i < 100 && !lock.try_lock(); ++i) Sleep(1);
        if (!lock.owns_lock()) note("device {}: controller slots busy, left to the game", device ? deviceName(device) : "?");
        return lock.owns_lock();
    };
    if (connecting && !chosen) {
        std::unique_lock lock(*handler->mPlayerInputsLock, std::defer_lock);
        if (!tryLock(lock)) goto noLending;
        auto&           inputs = *handler->mPlayerInputs;
        // The user handle is the first field of XsapiHandle (the game's own code tests it there).
        auto userOf = [](GameCorePlayerInput& in) { return reinterpret_cast<void**>(&in.mMappedUser); };
        if (inputs.contains(0)) user = *userOf(inputs.at(0));
        // In a world player 1 keeps keyboard and mouse; a controller only becomes theirs if picked in the menu.
        if (gInWorld && user && inputs.contains(0)) {
            hiddenFirst = userOf(inputs.at(0));
            *hiddenFirst = nullptr;
        }
        std::set<int> players;
        {
            std::lock_guard idsLock(gPlayerIdsLock);
            players = gPlayerIds;
        }
        // A player who lost their controller first, then any empty slot.
        for (int pass = 0; pass < 2 && !lentTo; ++pass)
            for (auto& [id, input] : inputs)
                if (id > 0 && user && !*userOf(input) && gamepadsOf(input).empty() && (pass == 1 || players.contains(id))) {
                    lentTo  = userOf(input);
                    *lentTo = user;
                    note("device {}: reusing empty controller slot {}", deviceName(device), id);
                    break;
                }
    }
noLending:
    tHideUser = pad && !chosen;
    gDeviceCallback(token, context, device, time, now, before);
    tHideUser = false;
    if (lentTo || hiddenFirst) {
        // shortcut: if the lock stays busy the user is put back without it (one aligned pointer store), better than a freeze
        std::unique_lock lock(*handler->mPlayerInputsLock, std::defer_lock);
        tryLock(lock);
        if (lentTo && *lentTo == user) *lentTo = nullptr;
        if (hiddenFirst && !*hiddenFirst) *hiddenFirst = user;
    }
    if (connecting && !chosen) gLastConnect = {token, time, context};
}

// Experiment: sign in a second Xbox account (the Windows picker), then connect the free controller again as that
// account's: the game's user lookup for its device answers with the new user. The slots are logged afterwards.
static void accountTest() {
    account::signIn([](void* user) {
        if (!user) return note("account: no second account was signed in");
        account::gSecondUser = user;
        ll::thread::ClientThreadExecutor::getDefault().execute([user] {
            auto client  = ll::service::getClientInstance();
            auto handler = controllerHandler();
            if (!client || !handler || !gLastConnect.context) return note("account: the game is not ready for the controller");
            std::set<int> used;
            for (auto& [sub, other] : client->getMinecraftGame().getClientInstanceMap())
                if (other) used.insert(other->getControllerId());
            void* device = nullptr;
            int   slot   = -1;
            {
                std::lock_guard lock(*handler->mPlayerInputsLock);
                for (auto& [id, input] : *handler->mPlayerInputs)
                    if (!used.contains(id) && !gamepadsOf(input).empty()) {
                        device = gamepadsOf(input).front();
                        slot   = id;
                        (void)input.mGamepadSupport.release(); // as newPlayerFor: the device looks new to the game
                        input.mConnectionState = PlayerInputConnectionState::Disconnected;
                        break;
                    }
            }
            if (!device) return note("account: no free controller to give the account to");
            note("account: connecting the controller of slot {} again as the second account", slot);
            tUserForDevice = user;
            gDeviceCallback(gLastConnect.token, gLastConnect.context, device, gLastConnect.time, 1, 0);
            tUserForDevice = nullptr;
            ll::thread::ClientThreadExecutor::getDefault().executeAfter(
                [] {
                    if (auto c = ll::service::getClientInstance()) dumpPlayers(c->getMinecraftGame());
                },
                std::chrono::milliseconds(1500)
            );
        });
    });
}

// LeviLamina remembers the *last* ClientInstance created as "the" client. Players 2-4 get ClientInstances too, so
// after one joined it pointed at that player, and once the player left it pointed at freed memory: leaving and
// re-entering a world then crashed inside LeviLamina (and this mod used the same stale pointer). Keep it on player 1.
static std::atomic<ClientInstance*>* gLlClient = nullptr;

// LeviLamina's getClientInstance() is "mov rax, [rip+x]; ret" around that variable; find x.
static std::atomic<ClientInstance*>* findLlClientVar() {
    auto code = reinterpret_cast<uint8_t const*>(&ll::service::getClientInstance);
    for (int i = 0; i < 4; ++i) { // through jmp stubs
        if (code[0] == 0xE9) code += 5 + *reinterpret_cast<int32_t const*>(code + 1);
        else if (code[0] == 0xFF && code[1] == 0x25)
            code = *reinterpret_cast<uint8_t const* const*>(code + 6 + *reinterpret_cast<int32_t const*>(code + 2));
        else break;
    }
    for (int p = 0; p < 48; ++p) // mov r64, [rip+disp32]
        if ((code[p] & 0xFB) == 0x48 && code[p + 1] == 0x8B && (code[p + 2] & 0xC7) == 0x05)
            return reinterpret_cast<std::atomic<ClientInstance*>*>(
                const_cast<uint8_t*>(code + p + 7 + *reinterpret_cast<int32_t const*>(code + p + 3))
            );
    return nullptr;
}

LL_AUTO_TYPE_INSTANCE_HOOK(
    KeepPrimaryClient,
    ll::memory::HookPriority::Highest, // outside LeviLamina's own hook, so this runs after it
    ClientInstance,
    &ClientInstance::$ctor,
    void*,
    ClientInstanceArguments&& args
) {
    ClientInstance* primary = gLlClient ? gLlClient->load() : nullptr;
    auto            result  = origin(std::move(args));
    if (primary) gLlClient->store(primary);
    return result;
}

bool MyMod::load() {
    note("SplitScreenMod loading");
    account::install();
    for (int menus = 0; menus < 2; ++menus)
        for (int i = 0; i < 4; ++i)
            gUiBigger[menus][i] = std::clamp(account::configInt(fmt::format("{}{}", kUiSizeKey[menus], i + 1).c_str(), 0), 0, kUiBiggest);
    gLlClient = findLlClientVar(); // checked in enable(), once the client exists
    if (auto cb = findDeviceCallback()) {
        ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(cb), reinterpret_cast<ll::memory::FuncPtr>(&deviceCallbackDetour),
                         reinterpret_cast<ll::memory::FuncPtr*>(&gDeviceCallback), ll::memory::HookPriority::Normal);
        note("device callback at rva {:X}", cb - gameBase());
        if (auto lookup = findUserLookup(cb)) {
            ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(lookup), reinterpret_cast<ll::memory::FuncPtr>(&findUserDetour),
                             reinterpret_cast<ll::memory::FuncPtr*>(&gFindUser), ll::memory::HookPriority::Normal);
            note("user lookup at rva {:X}", lookup - gameBase());
        } else note("user lookup not found: extra controllers may all control player 1");
    } else note("device callback not found");
    // AppPlatform does not exist yet at load; follow it from creation until the game is up.
    std::thread([] {
        for (int i = 0; i < 60000; ++i) {
            if (ll::service::getAppPlatform()) hookPlatform();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }).detach();
    return true;
}

// research: bgfx::fatal (BC5E510: code, printf format, args): code 4 is device lost (the game only sets a flag), others fail fast
static ll::memory::FuncPtr gBgfxFatalOrig;
static void bgfxFatalDetour(Args8 code, Args8 fmt, Args8 c, Args8 d, Args8 e, Args8 f, Args8 g, Args8 h) {
    note("bgfx fatal {} from {:X}: {}", int(code), uintptr_t(_ReturnAddress()) - gameBase(), reinterpret_cast<char const*>(fmt));
    reinterpret_cast<void (*)(Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8)>(gBgfxFatalOrig)(code, fmt, c, d, e, f, g, h);
}
// research: bgfx view ids (setViewName BC75430, called once per frame-graph pass from E90124F); bgfx has 256 views
static ll::memory::FuncPtr gSetViewNameOrig;
static uintptr_t setViewNameDetour(Args8 ctx, Args8 id, Args8 name, Args8 d) {
    if (int v = uint16_t(id); v > gMaxViewId) gMaxViewId = v;
    if (gViewNames > 0) { // collect every view id with its name for 2 seconds, then log them in order
        static std::map<int, std::string>             seen;
        static std::chrono::steady_clock::time_point since;
        static std::mutex                              m;
        std::lock_guard                                lock(m);
        auto                                           now = std::chrono::steady_clock::now();
        if (seen.empty()) since = now;
        seen[uint16_t(id)] = name ? std::string(std::string_view(reinterpret_cast<char const*>(name)).substr(0, 48)) : "?";
        if (now - since > std::chrono::seconds(2)) {
            std::string line;
            for (auto& [v, n] : seen) line += fmt::format(" {}={}", v, n);
            note("bgfx views ({}):{}", seen.size(), line);
            seen.clear(), gViewNames = 0;
        }
    }
    return reinterpret_cast<uintptr_t (*)(Args8, Args8, Args8, Args8)>(gSetViewNameOrig)(ctx, id, name, d);
}
// E9011C0 starts a frame-graph pass on its bgfx view (the pass object is *arg4, its view id the word at +8). An id past
// 255 would write past bgfx's per-view arrays and freeze the game, so such passes share view 255: that screen draws
// wrong but the game keeps running (only if VV is turned up while 3+ players play; vvFits stops it on join)
static ll::memory::FuncPtr gPassBeginOrig;
static uintptr_t passBeginDetour(Args8 a, Args8 b, Args8 c, Args8 d, Args8 e, Args8 f, Args8 g, Args8 h) {
    if (auto pass = d ? *reinterpret_cast<char**>(d) : nullptr) {
        auto& id = *reinterpret_cast<uint16_t*>(pass + 8);
        if (id > 255 && id != 0xFFFF) {
            static std::atomic<int> told{0};
            if (!told++) note("bgfx view {} past 255: sharing view 255 (lower reflections/bloom/upscaling for 3+ players)", id);
            id = 255;
        }
    }
    return reinterpret_cast<uintptr_t (*)(Args8, Args8, Args8, Args8, Args8, Args8, Args8, Args8)>(gPassBeginOrig)(a, b, c, d, e, f, g, h);
}
// research "watchst": hardware write watchpoint (DR0) on bgfx's single-threaded flag (s_ctx + 0x1ebf2f1) on every thread
static uintptr_t gWatchAddr = 0;
static void armWatch() {
    auto ctx = *reinterpret_cast<uintptr_t*>(gameBase() + 0xBC6246F + 0x6e7d2d9);
    if (!ctx) return note("watchst: no bgfx context");
    gWatchAddr = ctx + 0x1ebf2f1;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te{sizeof(te)};
    int armed = 0;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == GetCurrentThreadId()) continue;
        HANDLE t = OpenThread(THREAD_ALL_ACCESS, FALSE, te.th32ThreadID);
        if (!t) continue;
        SuspendThread(t);
        CONTEXT c{};
        c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
        if (GetThreadContext(t, &c)) {
            c.Dr0 = gWatchAddr, c.Dr7 = (c.Dr7 & ~0xF0003ull) | 1 | (1ull << 16); // L0, write, 1 byte
            armed += SetThreadContext(t, &c) ? 1 : 0;
        }
        ResumeThread(t), CloseHandle(t);
    }
    CloseHandle(snap);
    note("watchst: flag {:X} = {}, armed on {} threads", gWatchAddr, *reinterpret_cast<uint8_t*>(gWatchAddr), armed);
}
// research "watchgui N": hardware read/write watchpoint (DR1, 4 bytes) on player N's stored pixel height of its part
// (GuiData screen size data, 4th float), on every thread; "watchgui 0" takes it off. Each new reader is logged once.
static void armGuiWatch(uintptr_t addr) {
    if (addr) gGuiWatch = addr;
    std::thread([addr] {
        HANDLE        snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        THREADENTRY32 te{sizeof(te)};
        int           armed = 0;
        for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == GetCurrentThreadId()) continue;
            HANDLE t = OpenThread(THREAD_ALL_ACCESS, FALSE, te.th32ThreadID);
            if (!t) continue;
            SuspendThread(t);
            CONTEXT c{};
            c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
            if (GetThreadContext(t, &c)) {
                c.Dr1 = addr;
                // L1, read/write, 4 bytes (8 when the address is 8-aligned)
                c.Dr7 = (c.Dr7 & ~(0xF00000ull | 0xCull)) | (addr ? (4 | (((addr & 7) ? 0xFull : 0xBull) << 20)) : 0);
                armed += SetThreadContext(t, &c) ? 1 : 0;
            }
            ResumeThread(t), CloseHandle(t);
        }
        CloseHandle(snap);
        note("watchgui: {:X} armed on {} threads", addr, armed);
    }).join();
}
// research: log where exceptions are thrown (first 40 distinct stacks), to find what cuts a VV frame short with 3+ players
static LONG CALLBACK exceptionLogger(EXCEPTION_POINTERS* info) {
    auto code = info->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_SINGLE_STEP && (info->ContextRecord->Dr6 & 2)) {
        static std::set<uintptr_t> seen;
        static std::mutex          m;
        static uintptr_t           run = 0;
        if (run != gGuiWatch) {
            std::lock_guard lock(m);
            seen.clear(), run = gGuiWatch;
        }
        auto                       rip = info->ContextRecord->Rip - gameBase();
        uintptr_t                  ctx = gCtx;
        int                        drawn = ctx ? *reinterpret_cast<uint8_t*>(ctx + 0x74) : -1;
        bool                       fresh;
        {
            std::lock_guard lock(m);
            fresh = seen.size() < 80 && seen.insert(rip * 8 + uintptr_t(drawn & 7)).second;
        }
        if (fresh) {
            void*       frames[16];
            USHORT      n = RtlCaptureStackBackTrace(0, 16, frames, nullptr);
            std::string where;
            for (USHORT i = 0; i < n; ++i)
                if (auto a = uintptr_t(frames[i]); a >= gameBase() && a < gameBase() + 0x13847000) where += fmt::format(" {:X}", a - gameBase());
            note("watchgui: rip {:X} drawing player {} at{}", rip, drawn + 1, where);
        }
        info->ContextRecord->Dr6 = 0;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == EXCEPTION_SINGLE_STEP && (info->ContextRecord->Dr6 & 1)) {
        void*       frames[24];
        USHORT      n = RtlCaptureStackBackTrace(0, 24, frames, nullptr);
        std::string where;
        for (USHORT i = 0; i < n; ++i)
            if (auto a = uintptr_t(frames[i]); a >= gameBase() && a < gameBase() + 0x13847000) where += fmt::format(" {:X}", a - gameBase());
        note("watchst: flag now {} by thread {} rip {:X} at{}", *reinterpret_cast<uint8_t*>(gWatchAddr), GetCurrentThreadId(),
             info->ContextRecord->Rip - gameBase(), where);
        info->ContextRecord->Dr6 = 0;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code != 0xE06D7363 && code != EXCEPTION_ACCESS_VIOLATION && code != 0xC0000409) return EXCEPTION_CONTINUE_SEARCH;
    void* frames[24];
    USHORT n    = RtlCaptureStackBackTrace(0, 24, frames, nullptr);
    auto   base = gameBase(), end = base + 0x13847000;
    std::string where;
    uintptr_t   key = code;
    for (USHORT i = 0, shown = 0; i < n && shown < 12; ++i)
        if (auto a = uintptr_t(frames[i]); a >= base && a < end) where += fmt::format(" {:X}", a - base), key = key * 31 + a, ++shown;
    static std::mutex          m;
    static std::set<uintptr_t> seen;
    {
        std::lock_guard lock(m);
        if (seen.size() >= 40 || !seen.insert(key).second) return EXCEPTION_CONTINUE_SEARCH;
    }
    note("exception {:X} thread {} at{}", code, GetCurrentThreadId(), where);
    return EXCEPTION_CONTINUE_SEARCH;
}
bool MyMod::enable() {
    AddVectoredExceptionHandler(1, exceptionLogger);
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0xBC5E510), reinterpret_cast<ll::memory::FuncPtr>(&bgfxFatalDetour),
                     &gBgfxFatalOrig, ll::memory::HookPriority::Normal);
    note("SplitScreenMod enabling");
    overlay::install(); // the game's Direct3D is up by now (at load a device could not be made yet)
    pads::start([](pads::Pad const& pad, uint16_t pressed) { // on the controllers' thread
        if (pressed & (pads::kStart | pads::kHome))
            gPadPressedAt[pad.index] = std::chrono::steady_clock::now().time_since_epoch().count();
        if (overlay::isOpen(pad.index)) return overlay::press(pad.index, pressed);
        onGameThread([pad] { takeMenus(pad); });
        if (pressed & pads::kHome) onGameThread([pad] { homePressed(pad); });
        // Start on a controller that is not playing opens its menu at once: the game's own join prompt serves one
        // controller at a time (and none while the world is paused)
        if (pressed & pads::kStart)
            onGameThread([pad] {
                auto client     = ll::service::getClientInstance();
                int  controller = controllerOfPad(pad);
                if (!client || controller < 0 || !ll::service::getLevel() || overlay::isOpen(pad.index)) return;
                auto& game = client->getMinecraftGame();
                for (auto& [sub, c] : game.getClientInstanceMap())
                    if (c && c->getControllerId() == controller) return; // playing: Start is its own pause button
                note("menu: Start on controller {}, which is not playing", controller);
                askToJoin(game, controller);
            });
    });
    if (!gLlClient || !ll::service::getClientInstance() || gLlClient->load() != ll::service::getClientInstance().as_ptr()) {
        note("LeviLamina client pointer not found: leaving a world with several players may crash");
        gLlClient = nullptr;
    }
    hookPlatform();
    auto client = ll::service::getClientInstance();
    if (!gPlatformHooked || !client) {
        note("ERROR: game not ready (platform hooked: {}, client: {})", gPlatformHooked.load(), bool(client));
        return false;
    }
    IMinecraftGame& game = client->getMinecraftGame();
    if (auto slot = findSlot(static_cast<IClientInstance*>(client.as_ptr()), &IClientInstance::calculateViewPortModifiers,
                             "calculateViewPortModifiers")) {
        ll::memory::hook(*slot, fn(&viewportDetour), reinterpret_cast<ll::memory::FuncPtr*>(&gViewportOriginal),
                         ll::memory::HookPriority::Normal);
        note("viewport at rva {:X}", reinterpret_cast<uintptr_t>(*slot) - gameBase());
        if (ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x65AAA00), fn(&sizeDetour), &gSizeOriginal,
                             ll::memory::HookPriority::Normal) == 0)
            note("sizing hooked");
        if (ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x4E0B490), fn(&frameDetour), &gFrameOriginal,
                             ll::memory::HookPriority::Normal) == 0)
            note("frame hooked");
        if (ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x53FB910), fn(&playerFrameDetour),
                             &gPlayerFrameOriginal, ll::memory::HookPriority::Normal) == 0)
            note("player frame hooked");
        if (ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0xC28CB10), fn(&rrDetour), &gRrOriginal,
                             ll::memory::HookPriority::Normal) == 0)
            note("render resolution hooked");
        if (ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x4CA9D50), fn(&uiProjDetour), &gUiProjOriginal,
                             ll::memory::HookPriority::Normal) == 0)
            note("interface projection hooked");
        if (ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x6C11670), fn(&scissorDetour), &gScissorOriginal,
                             ll::memory::HookPriority::Normal) != 0)
            note("ERROR: scissorDetour not hooked");
        if (ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x6C11CA0), fn(&clipDetour), &gClipOriginal,
                             ll::memory::HookPriority::Normal) != 0)
            note("ERROR: clipDetour not hooked");
        if (ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0xBC55D90), fn(&makeViewDetour), &gMakeViewOriginal,
                             ll::memory::HookPriority::Normal) == 0)
            note("interface view hooked");
        if (ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x52CDD40), fn(&oreRenderDetour), &gOreRenderOriginal,
                             ll::memory::HookPriority::Normal) == 0)
            note("ore ui render hooked");
        if (ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x6607B50), fn(&uiPassDetour), &gUiPassOriginal,
                             ll::memory::HookPriority::Normal) == 0)
            note("interface pass hooked");
    }
    if (auto slot = findSlot(static_cast<IClientInstance*>(client.as_ptr()), &IClientInstance::getNormalizedViewportSize,
                             "getNormalizedViewportSize")) {
        ll::memory::hook(*slot, fn(&normSizeDetour), reinterpret_cast<ll::memory::FuncPtr*>(&gNormSizeOriginal),
                         ll::memory::HookPriority::Normal);
        note("hud size at rva {:X}", reinterpret_cast<uintptr_t>(*slot) - gameBase());
    }
    if (auto slot = findSlot(&game, &IMinecraftGame::isSplitscreenJoinEnabled, "isSplitscreenJoinEnabled"))
        gJoinFn = reinterpret_cast<uintptr_t>(*slot);
    if (auto slot = findSlot(&game, &IMinecraftGame::canAddSplitscreenSubClient, "canAddSplitscreenSubClient")) {
        auto body = reinterpret_cast<uint8_t const*>(*slot);
        for (int p = 0; p < 64 && !gTryGetSubId; ++p)
            if (body[p] == 0xE8) {
                auto target = reinterpret_cast<uintptr_t>(body + p + 5) + *reinterpret_cast<int32_t const*>(body + p + 1);
                ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(target), reinterpret_cast<ll::memory::FuncPtr>(&tryGetSubIdDetour),
                                 reinterpret_cast<ll::memory::FuncPtr*>(&gTryGetSubId), ll::memory::HookPriority::Normal);
                note("sub id choice at rva {:X}", target - gameBase());
            }
        if (!gTryGetSubId) note("sub id choice not found: picking a saved player will not work");
    }
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x659CA50), reinterpret_cast<ll::memory::FuncPtr>(&startWorldDetour),
                     &gStartWorldOrig, ll::memory::HookPriority::Normal); // research, 1.26.60 only
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x10959C0), reinterpret_cast<ll::memory::FuncPtr>(&idWalkDetour),
                     &gIdWalkOrig, ll::memory::HookPriority::Normal); // 1.26.60 only
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x4EFD20), reinterpret_cast<ll::memory::FuncPtr>(&localNameDetour),
                     &gLocalNameOrig, ll::memory::HookPriority::Normal); // 1.26.60 only
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x25C5AD0), reinterpret_cast<ll::memory::FuncPtr>(&splitUserDetour),
                     &gSplitUserOrig, ll::memory::HookPriority::Normal); // research, 1.26.60 only
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x25C5CC0), reinterpret_cast<ll::memory::FuncPtr>(&splitLookDetour),
                     &gSplitLookOrig, ll::memory::HookPriority::Normal); // research, 1.26.60 only
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x69F3090), reinterpret_cast<ll::memory::FuncPtr>(&addCharacterDetour),
                     &gAddCharacterOrig, ll::memory::HookPriority::Normal); // research, 1.26.60 only
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x25C4670), reinterpret_cast<ll::memory::FuncPtr>(&createPersonaDetour),
                     &gCreatePersonaOrig, ll::memory::HookPriority::Normal); // research, 1.26.60 only
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x25C3400), reinterpret_cast<ll::memory::FuncPtr>(&personaOnUserDetour),
                     &gPersonaOnUserOrig, ll::memory::HookPriority::Normal); // research, 1.26.60 only
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x153BD40), reinterpret_cast<ll::memory::FuncPtr>(&inventoryUrlDetour),
                     &gInventoryUrlOrig, ll::memory::HookPriority::Normal); // research, 1.26.60 only
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x636AC20), reinterpret_cast<ll::memory::FuncPtr>(&inventoryStepDetour),
                     &gInventoryStepOrig, ll::memory::HookPriority::Normal); // research, 1.26.60 only
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x6359590), reinterpret_cast<ll::memory::FuncPtr>(&balanceStepDetour),
                     &gBalanceStepOrig, ll::memory::HookPriority::Normal); // research, 1.26.60 only
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x6343880), reinterpret_cast<ll::memory::FuncPtr>(&refreshEntDetour),
                     &gRefreshEntOrig, ll::memory::HookPriority::Normal); // research, 1.26.60 only
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x25ADCB0), reinterpret_cast<ll::memory::FuncPtr>(&playFabIdDetour),
                     &gPlayFabIdOrig, ll::memory::HookPriority::Normal); // 1.26.60 only
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x25AC1C0), reinterpret_cast<ll::memory::FuncPtr>(&personaInitDetour),
                     &gPersonaInitOrig, ll::memory::HookPriority::Normal); // 1.26.60 only
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x25BB3F0), reinterpret_cast<ll::memory::FuncPtr>(&savePersonaDetour),
                     &gSavePersonaOrig, ll::memory::HookPriority::Normal); // 1.26.60 only
    hookSlot(&game, &IMinecraftGame::addSubClientInstanceAndAssociateToUser, fn(&joinRequestDetour),
             "addSubClientInstanceAndAssociateToUser");
    hookSlot(client.as_ptr(), &IClientInstance::setViewportInfo, fn(&setViewportDetour), "setViewportInfo");
    hookSlot(client.as_ptr(), &IClientInstance::getViewportInfo, fn(&viewGetDetour<0>), "getViewportInfo");
    hookSlot(client.as_ptr(), &IClientInstance::getNormalizedViewportSize, fn(&viewGetDetour<1>), "getNormalizedViewportSize");
    hookSlot(client.as_ptr(), &IClientInstance::getNormalizedUICursorTransform, fn(&viewGetDetour<2>), "getNormalizedUICursorTransform");
    hookSlot(&game, &IMinecraftGame::update, fn(&gameUpdateDetour), "update");
    { // experiment: where the renderer's functions are in the game (our import stubs jump there)
        auto real = [](void* p) {
            auto c = static_cast<uint8_t const*>(p);
            for (int i = 0; i < 4 && c; ++i) {
                if (c[0] == 0xFF && c[1] == 0x25) c = *reinterpret_cast<uint8_t const* const*>(c + 6 + *reinterpret_cast<int32_t const*>(c + 2));
                else if (c[0] == 0xE9) c = c + 5 + *reinterpret_cast<int32_t const*>(c + 1);
                else if (c[0] == 0x48 && c[1] == 0xFF && c[2] == 0x25) c = *reinterpret_cast<uint8_t const* const*>(c + 7 + *reinterpret_cast<int32_t const*>(c + 3));
                else break;
            }
            return reinterpret_cast<uintptr_t>(c) - gameBase();
        };
        auto a = ll::memory::resolveIdentifier<void (GameRenderer::*)(float)>(&GameRenderer::renderCurrentFrame);
        auto b = ll::memory::resolveIdentifier<void (GameRenderer::*)(mce::RenderContext&, bool)>(&GameRenderer::createRenderGraph);
        note("vv: renderCurrentFrame at rva {:X} (stub {:02X}), createRenderGraph at rva {:X}", real(a),
             fmt::join(static_cast<uint8_t const*>(static_cast<void*>(a)), static_cast<uint8_t const*>(static_cast<void*>(a)) + 12, " "), real(b));
        { // research: the hops from our stub for ScreenView::_handlePointerLocation (the last one in the game is the function)
            auto c = reinterpret_cast<uint8_t const*>(ll::memory::resolveIdentifier<void (ScreenView::*)(glm::vec2 const&, FocusImpact, bool, bool)>(&ScreenView::_handlePointerLocation));
            for (int i = 0; i < 4 && c; ++i) {
                note("ptr: hop {} at {:X} (rva {:X})", i, uintptr_t(c), uintptr_t(c) - gameBase());
                if (c[0] == 0xFF && c[1] == 0x25) c = *reinterpret_cast<uint8_t const* const*>(c + 6 + *reinterpret_cast<int32_t const*>(c + 2));
                else if (c[0] == 0xE9) c = c + 5 + *reinterpret_cast<int32_t const*>(c + 1);
                else if (c[0] == 0x48 && c[1] == 0xFF && c[2] == 0x25) c = *reinterpret_cast<uint8_t const* const*>(c + 7 + *reinterpret_cast<int32_t const*>(c + 3));
                else break;
            }
        }
    }
    if (auto coh = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"cohtml.WindowsDesktop.dll"))) // 1.26.60 only
        ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(coh + 0x557960), reinterpret_cast<ll::memory::FuncPtr>(&cohMouseDetour), &gCohMouseOrig,
                         ll::memory::HookPriority::Normal);
    else note("ptr: cohtml not loaded yet");
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x4CCE060), reinterpret_cast<ll::memory::FuncPtr>(&scenePtrDetour),
                     &gScenePtrOrig, ll::memory::HookPriority::Normal); // research, 1.26.60 only
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x6BFBBF0), reinterpret_cast<ll::memory::FuncPtr>(&declarePassesDetour),
                     &gDeclareOrig, ll::memory::HookPriority::Normal);
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x5359660), reinterpret_cast<ll::memory::FuncPtr>(&shadowCamDetour),
                     &gShadowCamOrig, ll::memory::HookPriority::Normal);
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x4E08BB0), reinterpret_cast<ll::memory::FuncPtr>(&shadowPreDetour),
                     &gShadowPreOrig, ll::memory::HookPriority::Normal);
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0xBB4B6E0), reinterpret_cast<ll::memory::FuncPtr>(&cascadeDetour),
                     &gCascadeOrig, ll::memory::HookPriority::Normal);
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0xBB4A800), reinterpret_cast<ll::memory::FuncPtr>(&cascListDetour),
                     &gCascListOrig, ll::memory::HookPriority::Normal);
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0xBB600D0), reinterpret_cast<ll::memory::FuncPtr>(&fpPassDetour),
                     &gFpPassOrig, ll::memory::HookPriority::Normal);
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0xBB640D0), reinterpret_cast<ll::memory::FuncPtr>(&cloudPassDetour),
                     &gCloudPassOrig, ll::memory::HookPriority::Normal);
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x567BC30), reinterpret_cast<ll::memory::FuncPtr>(&mat4Detour),
                     &gMat4Orig, ll::memory::HookPriority::Normal);
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x567ADB0), reinterpret_cast<ll::memory::FuncPtr>(&vec4Detour),
                     &gVec4Orig, ll::memory::HookPriority::Normal);
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x55F0C90), reinterpret_cast<ll::memory::FuncPtr>(&frameImplDetour),
                     &gFrameImplOrig, ll::memory::HookPriority::Normal);
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0xBB95720), reinterpret_cast<ll::memory::FuncPtr>(&drawSceneDetour),
                     &gDrawSceneOrig, ll::memory::HookPriority::Normal);
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0xBB44450), reinterpret_cast<ll::memory::FuncPtr>(&viewsDetour),
                     &gViewsOrig, ll::memory::HookPriority::Normal);
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x66341B0), reinterpret_cast<ll::memory::FuncPtr>(&buildViewDetour),
                     &gBuildViewOrig, ll::memory::HookPriority::Normal);
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x66226B0), reinterpret_cast<ll::memory::FuncPtr>(&endFrameDetour),
                     &gEndFrameOrig, ll::memory::HookPriority::Normal);
    patchVvAll(true); // VV for every split-screen player
    patchBgfxDynamicTextures();
    patchBgfxSingleThreaded();
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0x895850), reinterpret_cast<ll::memory::FuncPtr>(&pushGfxDetour),
                     &gPushGfxOrig, ll::memory::HookPriority::Normal);
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0xE9011C0), reinterpret_cast<ll::memory::FuncPtr>(&passBeginDetour),
                     &gPassBeginOrig, ll::memory::HookPriority::Normal);
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0xBC75430), reinterpret_cast<ll::memory::FuncPtr>(&setViewNameDetour),
                     &gSetViewNameOrig, ll::memory::HookPriority::Normal);
    ll::memory::hook(reinterpret_cast<ll::memory::FuncPtr>(gameBase() + 0xBC62A90), reinterpret_cast<ll::memory::FuncPtr>(&bgfxInitDetour),
                     &gBgfxInitOrig, ll::memory::HookPriority::Normal);
    { // experiment: inline hooks, the game also calls these directly, past the vtable
        auto inlineHook = [](ll::memory::FuncPtr* slot, ll::memory::FuncPtr detour, char const* name) {
            if (!slot) return;
            ll::memory::hook(*slot, detour, &gCfg[name].origin, ll::memory::HookPriority::Normal);
            note("Hooked {} inline at rva {:X}", name, reinterpret_cast<uintptr_t>(*slot) - gameBase());
        };
        auto client = ll::service::getClientInstance();
        if (client) {
            inlineHook(findSlot(client.as_ptr(), &IClientInstance::isSplitScreenActive, "isSplitScreenActive"), fn(&splitActiveDetour), "isSplitScreenActive");
            inlineHook(findSlot(client.as_ptr(), &IClientInstance::getSplitScreenCount, "getSplitScreenCount"), fn(&splitCountDetour<0>), "client getSplitScreenCount");
        }
        inlineHook(findSlot(&game, &IMinecraftGame::getSplitScreenCount, "getSplitScreenCount"), fn(&splitCountDetour<1>), "game getSplitScreenCount");
    }
    ll::thread::ClientThreadExecutor::getDefault().execute(pollTrigger);
    note("SplitScreenMod enabled ({} hooks)", gHooks.size());
    return true;
}

bool MyMod::disable() {
    for (auto& h : gHooks) ll::memory::modify(h.slot, sizeof(*h.slot), [&] { *h.slot = h.original; });
    gHooks.clear();
    gPlatformHooked = false;
    return true;
}

} // namespace my_mod

LL_REGISTER_MOD(my_mod::MyMod, my_mod::MyMod::getInstance());
