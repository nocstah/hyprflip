#pragma once
#include "CardDrop.hpp"
#include "CardFrames.hpp"
#include "CardPicker.hpp"
#include "CloseLedger.hpp"
#include "ContainerABI.hpp"
#include "FaceSwitcher.hpp"
#include "FlipTransformer.hpp"
#include "InputGuard.hpp"
#include "Stage.hpp"
#include "Timeline.hpp"
#include <array>
#include <chrono>
#include <hyprland/src/config/values/ConfigValues.hpp>
#include <hyprland/src/desktop/view/Group.hpp>
#include <hyprland/src/managers/eventLoop/EventLoopManager.hpp>
#include <hyprland/src/plugins/PluginAPI.hpp>
#include <map>
#include <optional>

namespace Hyprflip {
struct Settings {
    SP<Config::Values::Int> duration, cardGap, fullscreenDivider, switcherDelay, swipeFingers;
    SP<Config::Values::Bool> nearbyCard, switcher, enabled, notifications, cardFrame, dragToAdd, accentRing,
        desktopNotifications;
    SP<Config::Values::Float> perspective, retreat;
    SP<Config::Values::String> transition, accentColor, dividerColor;
};
struct Result {
    bool ok;
    std::string message;
};

class Controller {
  public:
    Controller(HANDLE handle, Settings settings);
    ~Controller();
    Result action(const std::string &action);
    std::string status();
    bool inContainer();
    // Apps on the focused card's visible face; 0 outside multi-app cards.
    size_t faceSize();
    bool protectsWorkspace(uint32_t workspace) const;
    // Narrower than protectsWorkspace: native cards may chill as one window.
    bool blocksChill(uint32_t workspace) const;
    // The whole card's rectangle for any of its apps, so tools that treat a
    // group as one window (Chill) can measure the card instead of one pane.
    std::optional<CBox> cardBox(const std::string &window) const;
    // The multi-app card a window is in (the focused window for an empty
    // address): its id and the apps on its shown face. Only a card's own
    // windows count; nearby_card never applies here.
    std::optional<std::pair<uint64_t, size_t>> cardOf(const std::string &window);
    bool placeCard(const std::string &window, CBox box);
    void notify(const Result &result);

  private:
    Result floating();
    Result fullscreen();
    Result restore(const std::string &arguments);
    struct ScopedMutating {
        bool &flag;
        bool previous;
        explicit ScopedMutating(bool &target) : flag(target), previous(target) { flag = true; }
        ~ScopedMutating() { flag = previous; }
        ScopedMutating(const ScopedMutating &) = delete;
        ScopedMutating &operator=(const ScopedMutating &) = delete;
    };
    struct Pair {
        uint64_t id = 0;
        std::array<PHLWINDOWREF, 2> windows{};
        WP<Desktop::View::CGroup> group{};
        bool previousLock = false;
        uint64_t containerID = 0, providerEpoch = 0;
        bool frame = false;
        // The face shown before the current one: a tap of the flip key on a
        // card with three or more faces goes back to it.
        std::optional<unsigned> lastFace{};
        // A window covering the card (card <id> cover): alone on an extra face
        // after the card's own, which status and face numbers leave out.
        PHLWINDOWREF cover{};
        // A window on the face the card shows again when the cover leaves.
        PHLWINDOWREF uncoverTo{};
        // The program that manages the card, such as OmaRelay (card <id> owner, restore … owner): a mark that
        // panels show and updates keep, never a lock. It lasts as long as the card.
        std::string owner{};
        // Per-card spacing override between apps on a face (card <id> gap <0..128|default>): unset follows card_gap.
        std::optional<int64_t> gap{};
    };
    struct State {
        // Faces 0..count-1; a plain pair always has two.
        std::array<std::vector<PHLWINDOW>, CONTAINER_MAX_FACES> faces;
        std::array<PHLWINDOW, CONTAINER_MAX_FACES> focused;
        std::array<bool, CONTAINER_MAX_FACES> vertical{};
        std::array<std::array<double, CONTAINER_MAX_PANES>, CONTAINER_MAX_FACES> ratios{};
        unsigned count = 2;
        unsigned active = 0;
        unsigned next() const { return (active + 1) % count; }
        // The face some steps along the row, which goes round.
        unsigned ahead(unsigned face, int steps) const {
            return unsigned(((int(face) + steps) % int(count) + int(count)) % int(count));
        }
        // A face's own name, or Front, Back, then Face N.
        std::array<std::string, CONTAINER_MAX_FACES> names;
        std::string name(unsigned face) const { return faceName(face, names[face]); }
        bool unfolded = false;
        CBox geometry;
        bool contains(PHLWINDOW window) const;
        std::vector<PHLWINDOWREF> windows() const;
    };
    struct Turn {
        uint64_t pairID;
        unsigned source;
        Timeline timeline;
        std::chrono::steady_clock::time_point last;
        std::shared_ptr<Pose> pose;
        std::vector<FlipTransformer *> transformers;
        std::vector<PHLWINDOWREF> windows;
        CBox geometry;
        PHLMONITORREF monitor;
        PHLWORKSPACEREF workspace;
        std::optional<uint32_t> triggerKey;
        std::vector<CBox> windowGeometry;
        bool previewReturn = false;
        // A swipe holds the faces under the fingers; the timeline waits.
        // `shown` glides towards `goal` each frame; after the fingers lift a
        // spring carries `speed` on to `goal`, the face it settles on.
        bool dragging = false, settling = false;
        double goal = 0, shown = 0, speed = 0;
        // The face the turn goes to: the next one round.
        unsigned target = 1;
        unsigned face(bool second) const { return second ? target : source; }
        // A face's place in Pose::faces.
        unsigned slot(unsigned face) const { return pose->mode == Transition::Strip ? face : face == target; }
        // The face in view, whose windows are live. The rest of the turn shows pictures of the others.
        unsigned live = 0;
        float sign() const { return target > source ? 1.F : -1.F; }
        // A slide along the faces, in faces: signed, the short way round.
        static float travel(unsigned from, unsigned to, unsigned count) {
            const unsigned ahead = (to + count - from) % count;
            return ahead * 2 <= count ? float(ahead) : -float(count - ahead);
        }
    };
    Pair *find(PHLWINDOW window);
    // The card a card key acts on: the focused window's, or with nearby_card on, the only card shown on the focused
    // window's workspace when that window is in none (a terminal beside its card).
    Pair *cardFor(PHLWINDOW window);
    Pair *find(uint64_t id);
    bool valid(const Pair &pair) const;
    std::optional<State> state(const Pair &pair) const;
    const ContainerAPI *provider(uint64_t epoch = 0) const;
    void discardContainer(const Pair &pair);
    void reconcile();
    void syncFrames();
    std::vector<CardFrameView> frameViews() const;
    std::vector<CardDropOffer> dropOffers(PHLWINDOW window) const;
    std::optional<CardDropOffer> screenOffer(const std::string &id, PHLWINDOW anchor, uint64_t &card) const;
    Result dropAttach(PHLWINDOW window, const CardDropOffer &offer);
    std::unique_ptr<CardDrop> m_drop;
    std::string pickEligible(PHLWINDOW window) const;
    Result pickAction(const std::string &arguments);
    Result commitPick(const PickPlan &plan);
    std::unique_ptr<CardPicker> m_picker;
    Result dispatch(const std::string &action);
    void deferReconcile();
    void onFrame(PHLMONITOR monitor);
    void finish(bool applyDestination = true);
    void select(Pair &pair, unsigned index, bool focus = true);
    // A picture of one face: as it looks once turned to, or `now`, as it is in
    // sight this moment. In fullscreen the card is left on that face.
    SP<Render::IFramebuffer> capture(Pair &pair, const State &state, unsigned face, const PHLMONITOR &monitor,
                                     std::string &error, bool now = false);
    // A face of the turning card that another one is live beside: its apps and,
    // except in a flip, the picture that stands for it.
    void depict(Pair &pair, const State &state, unsigned face);
    // Lets another face of the turning card come into view.
    void enliven(Pair &pair, const State &state, unsigned face, bool focus = true);
    // Lets the apps of the faces still to come draw, so that these come into view up to date.
    void wake(Pair &pair, const State &state, std::chrono::steady_clock::time_point now);
    void damage(const Pair &pair);
    void detach();
    Result mark(const std::string &target = {});
    Result pair(bool multiApp = false);
    Result adopt(const std::string &front, const std::string &back);
    // A card addressed by its id (target) turns without taking the focus.
    // `to` picks a face; by default the card turns to the next one round.
    Result flip(std::optional<Transition> preview = std::nullopt, Pair *target = nullptr,
                std::optional<unsigned> to = std::nullopt);
    Result show(Pair &pair, unsigned side);
    // The face holding only the card's cover, when it has one. A card keeps
    // two faces of its own besides.
    std::optional<unsigned> coverFace(const Pair &pair, const State &state) const;
    // The faces scripts see and number: all but the cover's, in order.
    static std::vector<unsigned> ownFaces(const State &state, std::optional<unsigned> cover);
    // The face the card shows again when its cover leaves.
    unsigned returnFace(const Pair &pair, const State &state, unsigned cover) const;
    // The face status reports as shown, counted among the card's own: while the
    // cover shows, the face it returns to.
    unsigned reportedFace(const Pair &pair, const State &state) const;
    Result cover(Pair &pair, const std::string &address);
    Result uncover(Pair &pair);
    Result cardAttach(Pair &pair, const std::string &arguments);
    Result cardAction(const std::string &arguments);
    Result dropzoneAction(const std::string &arguments);
    Result stageAction(const std::string &arguments);
    // The flip key: a tap turns; on a card with three or more faces it goes
    // back to the last face, and holding it opens the face switcher.
    Result flipKey();
    Result switcherAction(const std::string &arguments);
    // Turns the focused card straight to face n, counted from 1.
    Result showFace(const std::string &number);
    Result nameFace(Pair &pair, unsigned face, const std::string &name);
    void openSwitcher();
    void commitSwitch();
    void cancelSwitch();
    bool switchHeld() const;
    bool switcherKey(const IKeyboard::SKeyEvent &key);
    bool switcherButton(const IPointer::SButtonEvent &event, Event::SCallbackInfo &info);
    void remember(Pair &pair, unsigned shown, unsigned next);
    // A sideways swipe over a card with three or more faces slides them
    // under the fingers and settles on the nearest face when they lift.
    bool swipeBegin(uint32_t fingers);
    void swipeUpdate(Vector2D delta);
    void swipeEnd(bool cancelled);
    Result peek();
    Result endPeek();
    bool canReturnPeek() const;
    Result unpair();
    // Dissolves a card or pair where it is, leaving its apps as windows.
    Result ungroup(Pair &pair);
    Result attach(bool vertical, bool newFace = false);
    Result release();
    Result workspace(uint32_t destination, bool follow);
    // scripted: the silent move by id, guarded by scriptBusy instead of inputBusy.
    Result moveCard(Pair &pair, const std::string &destination, bool follow, bool scripted = false);
    Result move(char direction);
    Result unfold();
    Result editContainer(ContainerEdit operation, const std::string &target = "");
    Result swapFacePanes();
    Result arrangeFace(const std::string &arguments);
    Result replacePane(const std::string &arguments);
    std::string unavailable(PHLWINDOW window) const;
    bool isCoverOnly(PHLWINDOW window) const;
    bool inputBusy() const;
    InputState input(const std::vector<PHLWINDOW> &targets) const;
    // Input that an id-addressed silent action on these windows would disturb.
    bool scriptBusy(const std::vector<PHLWINDOW> &targets) const;
    std::vector<PHLWINDOW> members(const Pair &pair) const;
    std::string animationFallback(PHLWINDOW a, PHLWINDOW b) const;
    void onClose(PHLWINDOW window);
    // Where a window sits in a card, in status's own-face numbering: a cover has a
    // card and no face; a window in no card has neither.
    ClosePlace placeOf(PHLWINDOW window);
    // Records why a window closed, for a requested or killed close or for any
    // card member or cover; taken before the card changes.
    void noteClose(PHLWINDOW window, const ClosePlace &place, bool dissolved);
    void onFocus(PHLWINDOW window);
    void settleInput();
    HANDLE m_handle;
    Settings m_settings;
    PHLWINDOWREF m_marked;
    std::vector<Pair> m_pairs;
    uint64_t m_nextID = 1;
    std::optional<Turn> m_turn;
    struct Peek {
        uint64_t pairID;
        unsigned source;
        std::optional<uint32_t> triggerKey;
        PHLWORKSPACEREF workspace;
        PHLMONITORREF monitor;
        CBox geometry;
        std::vector<PHLWINDOWREF> windows;
    };
    std::optional<Peek> m_peek;
    struct Switch {
        uint64_t pairID;
        std::optional<uint32_t> key; // the flip key while it is down; none from IPC
        unsigned selected, count;
        bool open = false, scripted = false;
    };
    std::optional<Switch> m_switch;
    std::unique_ptr<FaceSwitcher> m_switcher;
    SP<CEventLoopTimer> m_switchTimer;
    UP<SEventLoopDoLaterLock> m_switchLater;
    std::optional<uint32_t> m_switchButton;
    bool m_switchClick = false;
    uint64_t m_switchGeneration = 0;
    bool m_forceStrip = false, m_swipeCapture = false;
    struct Swipe {
        uint64_t pairID;
        double width, moved = 0, velocity = 0; // moved and velocity in card widths
        uint32_t lastTime = 0;
        bool started = false;
    };
    std::optional<Swipe> m_swipe;
    std::shared_ptr<FlipShader> m_shader;
    std::unique_ptr<CardFrames> m_frames;
    PHLMONITORREF m_renderingMonitor;
    SP<CEventLoopTimer> m_timer;
    UP<SEventLoopDoLaterLock> m_reconcileLater, m_keyLater, m_frameLater, m_dropLater, m_pickLater;
    std::vector<CHyprSignalListener> m_listeners;
    std::optional<uint32_t> m_eventKey;
    // Keys down now, and the last release, to tell a held key's repeat from a new press.
    std::vector<uint32_t> m_keysDown;
    std::optional<std::pair<uint32_t, uint32_t>> m_lastRelease; // keycode, time in ms
    bool m_mutating = false;
    bool m_stopping = false;
    // The plugin file this core was loaded from, as status reports it, so that a helper can tell whether the
    // installed file is the one running: {"path","inode","size","mtime_ns"}, or null when it could not be read.
    std::string m_loadedFile = "null";
    std::string m_lastFallback;
    double m_captureMs = 0;
    unsigned m_glassDrawn = 0, m_glassMissed = 0; // of the last turn, in windows over all its frames
    struct Reservation {
        uint32_t workspace;
        std::chrono::steady_clock::time_point until;
    };
    std::map<std::string, Reservation> m_reservations;
    struct Dropzone {
        PHLWINDOWREF anchor;
        double x = 0, y = 0, w = 0, h = 0;
        std::string label;
        bool screen = false; // a band at the top of the anchor's monitor: x, y, w and h are unused
    };
    std::map<std::string, Dropzone> m_dropzones;
    std::optional<uint32_t> m_movingWorkspace;
    // Close requests and kills as they happen, and the recent closes status reports.
    CloseLedger m_closes;
    CloseWatch m_closeWatch;
    StageManager m_stages;
};
} // namespace Hyprflip
