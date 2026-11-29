#include <Geode/Geode.hpp>
#include <Geode/loader/SettingV3.hpp>
#include <Geode/modify/EndLevelLayer.hpp>
#include <Geode/modify/LevelBrowserLayer.hpp>
#include <Geode/modify/LevelCell.hpp>
#include <Geode/modify/LevelInfoLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/ui/Notification.hpp>
#include <algorithm>
#include <chrono>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

using namespace geode::prelude;

namespace {

// Keeps exactly one object alive in a slot (releases the old one)
template <class T>
void keepOnly(T*& slot, T* value) {
    if (value) {
        value->retain();
    }

    if (slot) {
        slot->release();
    }

    slot = value;
}

// ============================================================
//  The list the player opened the current level from
// ============================================================

GJSearchObject* s_search = nullptr;   // null for lists we can't page through
CCArray* s_levels = nullptr;

// ============================================================
//  Result of the background search for a level on a later page
// ============================================================

enum class AheadState {
    None,
    Found,
    NoMore
};

AheadState s_aheadState = AheadState::None;
int s_aheadFromID = 0;                // the level this result belongs to
GJGameLevel* s_aheadLevel = nullptr;
GJSearchObject* s_aheadPage = nullptr;
CCArray* s_aheadLevels = nullptr;

void clearAhead() {
    s_aheadState = AheadState::None;
    s_aheadFromID = 0;
    keepOnly<GJGameLevel>(s_aheadLevel, nullptr);
    keepOnly<GJSearchObject>(s_aheadPage, nullptr);
    keepOnly<CCArray>(s_aheadLevels, nullptr);
}

// From now on the page of the found level is "the list the player is in"
void commitAhead() {
    if (s_aheadPage && s_aheadLevels) {
        keepOnly(s_search, s_aheadPage);
        keepOnly(s_levels, s_aheadLevels);
    }
}

// ============================================================
//  Finding levels
// ============================================================

// Position of a level (by its ID) inside a list, or -1
int findLevelIndex(CCArray* levels, int levelID) {
    if (!levels) {
        return -1;
    }

    for (unsigned int i = 0; i < levels->count(); i++) {
        auto level = typeinfo_cast<GJGameLevel*>(levels->objectAtIndex(i));

        if (level && level->m_levelID.value() == levelID) {
            return static_cast<int>(i);
        }
    }

    return -1;
}

bool ratedOnly() {
    return Mod::get()->getSettingValue<bool>("rated-only");
}

// A level is rated when it has stars (or moons)
bool isRated(GJGameLevel* level) {
    if (!level) {
        return false;
    }

    if (level->m_stars.value() > 0) {
        return true;
    }

    // A downloaded copy may miss the rating: look at the list entry
    int index = findLevelIndex(s_levels, level->m_levelID.value());

    if (index >= 0) {
        auto entry = typeinfo_cast<GJGameLevel*>(
            s_levels->objectAtIndex(static_cast<unsigned int>(index))
        );

        if (entry && entry->m_stars.value() > 0) {
            return true;
        }
    }

    return false;
}

// Should the mod's buttons and keys work for this level?
bool featureAllowed(GJGameLevel* level) {
    if (!level || level->m_levelID.value() <= 0) {
        return false;
    }

    return !ratedOnly() || isRated(level);
}

// First level (starting from `from`) that the player has not completed yet
GJGameLevel* firstUnbeaten(CCArray* levels, int from) {
    if (!levels) {
        return nullptr;
    }

    auto stats = GameStatsManager::sharedState();
    bool onlyRated = ratedOnly();

    for (int i = from; i < static_cast<int>(levels->count()); i++) {
        auto level = typeinfo_cast<GJGameLevel*>(
            levels->objectAtIndex(static_cast<unsigned int>(i))
        );

        if (!level) {
            continue;
        }

        int id = level->m_levelID.value();

        if (id <= 0) {
            continue;
        }

        if (onlyRated && level->m_stars.value() <= 0) {
            continue;
        }

        if (stats->hasCompletedOnlineLevel(id)) {
            continue;
        }

        return level;
    }

    return nullptr;
}

// The level that "next" would open (no searching, only what is known)
GJGameLevel* findNextTarget(int currentID) {
    int index = findLevelIndex(s_levels, currentID);

    if (index < 0) {
        return nullptr;
    }

    if (auto next = firstUnbeaten(s_levels, index + 1)) {
        return next;
    }

    if (s_aheadState == AheadState::Found && s_aheadFromID == currentID) {
        return s_aheadLevel;
    }

    return nullptr;
}

void showMessage(char const* title, char const* text) {
    FLAlertLayer::create(title, text, "OK")->show();
}

// ============================================================
//  Songs
// ============================================================

// Numbers written like "123,456"
std::vector<int> parseNumbers(std::string const& text) {
    std::vector<int> result;
    int value = 0;
    int digits = 0;

    for (char c : text) {
        if (c >= '0' && c <= '9') {
            if (digits < 9) {
                value = value * 10 + (c - '0');
                digits++;
            }
        } else {
            if (digits > 0) {
                result.push_back(value);
            }

            value = 0;
            digits = 0;
        }
    }

    if (digits > 0) {
        result.push_back(value);
    }

    return result;
}

std::map<int, std::chrono::steady_clock::time_point> s_songRequests;

// Downloads a custom song (if it is missing). The same song is not
// requested again for 20 seconds, but it is requested again after that
// if it still has not arrived.
void prefetchSong(int songID) {
    if (songID <= 0) {
        return;
    }

    auto music = MusicDownloadManager::sharedState();

    if (music->isSongDownloaded(songID)) {
        return;
    }

    auto now = std::chrono::steady_clock::now();
    auto found = s_songRequests.find(songID);

    if (found != s_songRequests.end() &&
        now - found->second < std::chrono::seconds(20)) {
        return;
    }

    s_songRequests[songID] = now;

    log::info("Next Level Button: requesting song {}", songID);

    if (music->getSongInfoObject(songID)) {
        music->downloadSong(songID);
    } else {
        // Gets the song info first and then downloads the song
        music->getSongInfo(songID, true);
    }
}

// All custom songs a level needs (that are known at this moment)
void ensureLevelSongs(GJGameLevel* level) {
    if (!level) {
        return;
    }

    prefetchSong(level->m_songID);

    for (int id : parseNumbers(level->m_songIDs)) {
        prefetchSong(id);
    }
}

// Are all custom songs of the level on the disk?
bool songsReady(GJGameLevel* level) {
    auto music = MusicDownloadManager::sharedState();

    if (level->m_songID > 0 && !music->isSongDownloaded(level->m_songID)) {
        return false;
    }

    for (int id : parseNumbers(level->m_songIDs)) {
        if (id > 0 && !music->isSongDownloaded(id)) {
            return false;
        }
    }

    return true;
}

// ============================================================
//  Preloading a level in the background
// ============================================================

class LevelPrefetcher : public CCObject, public LevelDownloadDelegate {
public:
    inline static LevelPrefetcher* s_current = nullptr;

    int m_levelID = 0;
    bool m_finished = false;
    std::chrono::steady_clock::time_point m_started;

    ~LevelPrefetcher() {
        this->detach();
    }

    // Stops listening to the game's level manager
    void detach() {
        auto manager = GameLevelManager::sharedState();

        if (manager->m_levelDownloadDelegate ==
            static_cast<LevelDownloadDelegate*>(this)) {
            manager->m_levelDownloadDelegate = nullptr;
        }
    }

    static void start(GJGameLevel* level) {
        if (!level) {
            return;
        }

        auto manager = GameLevelManager::sharedState();
        int id = level->m_levelID.value();

        // The song from the list data can be requested right away
        ensureLevelSongs(level);

        if (manager->hasDownloadedLevel(id)) {
            // The level data is already here: only the extra songs are needed
            if (auto saved = manager->getSavedLevel(id)) {
                ensureLevelSongs(saved);
            }

            return;
        }

        // Already on its way
        if (s_current && s_current->m_levelID == id && !s_current->m_finished &&
            std::chrono::steady_clock::now() - s_current->m_started <
                std::chrono::seconds(30)) {
            return;
        }

        log::info("Next Level Button: downloading level {} in the background", id);

        auto prefetcher = new LevelPrefetcher();
        prefetcher->m_levelID = id;
        prefetcher->m_started = std::chrono::steady_clock::now();

        // Releases (and detaches) the previous one
        keepOnly(s_current, prefetcher);
        prefetcher->release();

        manager->m_levelDownloadDelegate = prefetcher;
        manager->downloadLevel(id, false, 0);
    }

    void levelDownloadFinished(GJGameLevel* level) override {
        m_finished = true;
        this->detach();

        log::info("Next Level Button: level {} downloaded", m_levelID);

        if (level) {
            ensureLevelSongs(level);
        }
    }

    void levelDownloadFailed(int) override {
        m_finished = true;
        this->detach();

        log::warn("Next Level Button: level {} could not be downloaded", m_levelID);
    }
};

// ============================================================
//  "Jump": the level the game should open after leaving
//  the current level
// ============================================================

GJGameLevel* s_jumpTarget = nullptr;   // the level to open (kept alive)
int s_jumpFromID = 0;                  // the level that was just left
bool s_jumpAutoPlay = false;           // start it right away?
std::chrono::steady_clock::time_point s_jumpTime;

int s_autoPlayID = 0;                  // a page that should start its level
std::chrono::steady_clock::time_point s_autoPlayTime;

void setJump(GJGameLevel* target, int fromID, bool autoPlay) {
    keepOnly(s_jumpTarget, target);
    s_jumpFromID = fromID;
    s_jumpAutoPlay = autoPlay;
    s_jumpTime = std::chrono::steady_clock::now();
}

void clearJump() {
    keepOnly<GJGameLevel>(s_jumpTarget, nullptr);
    s_jumpFromID = 0;
}

// Is there a fresh jump waiting for the page of this level?
bool jumpIsFor(int levelID) {
    if (!s_jumpTarget || levelID != s_jumpFromID) {
        return false;
    }

    auto age = std::chrono::steady_clock::now() - s_jumpTime;

    return age < std::chrono::seconds(15);
}

void wantAutoPlay(int levelID) {
    s_autoPlayID = levelID;
    s_autoPlayTime = std::chrono::steady_clock::now();
}

bool autoPlayIsFor(int levelID) {
    if (s_autoPlayID == 0 || s_autoPlayID != levelID) {
        return false;
    }

    auto age = std::chrono::steady_clock::now() - s_autoPlayTime;

    return age < std::chrono::seconds(60);
}

// Leaves the current level. The game goes back to the page of that
// level by itself, and the LevelInfoLayer hook turns that page into
// the page of `next`.
void openLevelPage(PlayLayer* playLayer, GJGameLevel* next) {
    int fromID = 0;

    if (playLayer->m_level) {
        fromID = playLayer->m_level->m_levelID.value();
    }

    bool autoPlay = Mod::get()->getSettingValue<bool>("start-immediately");

    GJGameLevel* target = next;

    // If the next level was preloaded, use the downloaded copy
    if (Mod::get()->getSettingValue<bool>("prefetch-next")) {
        auto manager = GameLevelManager::sharedState();
        int nextID = next->m_levelID.value();

        if (manager->hasDownloadedLevel(nextID)) {
            if (auto saved = manager->getSavedLevel(nextID)) {
                target = saved;
            }
        }

        // Make sure its songs are on the way
        ensureLevelSongs(target);
    }

    setJump(target, fromID, autoPlay);

    // The game's own "leave level" routine (stops music, resets state...)
    playLayer->onQuit();
}

// ============================================================
//  Button helpers
// ============================================================

// How wide a button really looks on screen (in game units)
float visualWidth(CCNode* button) {
    float width = button->getContentSize().width;

    if (auto inner = button->getChildByIndex(0)) {
        if (inner->getContentSize().width > 0.f) {
            width = inner->getContentSize().width * inner->getScaleX();
        }
    }

    return width * button->getScaleX();
}

// Button with an icon, drawn at the given size (in game units)
CCMenuItemSpriteExtra* makeIconButton(
    char const* frame,
    float size,
    CCObject* target,
    SEL_MenuHandler callback
) {
    auto sprite = CCSprite::createWithSpriteFrameName(frame);

    if (!sprite) {
        return nullptr;
    }

    float width = sprite->getContentSize().width;

    if (width > 0.f) {
        sprite->setScale(size / width);
    }

    return CCMenuItemSpriteExtra::create(sprite, target, callback);
}

// Green rectangular button with text
CCMenuItemSpriteExtra* makeTextButton(
    char const* text,
    int width,
    CCObject* target,
    SEL_MenuHandler callback
) {
    auto sprite = ButtonSprite::create(
        text,
        width,
        true,
        "bigFont.fnt",
        "GJ_button_01.png",
        30.f,
        0.8f
    );

    if (!sprite) {
        return nullptr;
    }

    return CCMenuItemSpriteExtra::create(sprite, target, callback);
}

// ============================================================
//  Looks through the following pages of the list for a level
//  that has not been beaten yet
// ============================================================

enum class LoadResult {
    Found,
    NoMore,      // the list has ended
    GaveUp,      // too many pages without a result
    Failed,
    Cancelled
};

class NextPageLoader : public CCObject, public LevelManagerDelegate {
public:
    using Done = std::function<void(GJGameLevel*, LoadResult)>;

    inline static NextPageLoader* s_current = nullptr;

    GJSearchObject* m_page = nullptr;
    std::string m_key;
    int m_fromID = 0;        // the level this search is for
    int m_pagesLeft = 10;
    bool m_finished = false;
    Done m_done;             // empty while searching in the background

    ~NextPageLoader() {
        if (m_page) {
            m_page->release();
        }
    }

    static NextPageLoader* current() {
        return s_current;
    }

    static void cancelCurrent() {
        if (s_current) {
            s_current->finish(nullptr, LoadResult::Cancelled);
        }
    }

    // Cancels a search that belongs to some other level
    static void cancelStale(int currentID) {
        if (s_current && s_current->m_fromID != currentID) {
            s_current->finish(nullptr, LoadResult::Cancelled);
        }
    }

    // Starts with the page that comes right after `lastPage`.
    // An empty `done` means: search quietly in the background.
    static void start(GJSearchObject* lastPage, int fromID, Done done, int maxPages) {
        // Only one search at a time
        cancelCurrent();

        if (!lastPage) {
            if (done) {
                done(nullptr, LoadResult::NoMore);
            }

            return;
        }

        auto firstPage = lastPage->getPageObject(lastPage->m_page + 1);

        if (!firstPage) {
            if (done) {
                done(nullptr, LoadResult::Failed);
            }

            return;
        }

        auto loader = new NextPageLoader();
        loader->m_fromID = fromID;
        loader->m_pagesLeft = maxPages;
        loader->m_done = std::move(done);

        keepOnly(loader->m_page, firstPage);
        keepOnly(s_current, loader);
        loader->release();

        loader->request();
    }

    // The player pressed Next while a background search was running:
    // from now on the search reports to `done`
    void attach(Done done) {
        m_done = std::move(done);
        m_pagesLeft = std::max(m_pagesLeft, 30);
    }

    // Stops listening to the game's level manager
    void detach() {
        auto manager = GameLevelManager::sharedState();

        if (manager->m_levelManagerDelegate ==
            static_cast<LevelManagerDelegate*>(this)) {
            manager->m_levelManagerDelegate = nullptr;
        }
    }

    // Asks for the current page (or takes it from the game's cache)
    void request() {
        auto manager = GameLevelManager::sharedState();

        m_key = m_page->getKey();

        if (auto cached = manager->getStoredOnlineLevels(m_key.c_str())) {
            this->handleLevels(cached);
            return;
        }

        manager->m_levelManagerDelegate = this;
        manager->getOnlineLevels(m_page);
    }

    void handleLevels(CCArray* levels) {
        if (m_finished) {
            return;
        }

        this->detach();

        // Empty page: the list has ended
        if (!levels || levels->count() == 0) {
            this->finish(nullptr, LoadResult::NoMore);
            return;
        }

        if (auto found = firstUnbeaten(levels, 0)) {
            // Remember the result (it is "committed" when the player jumps)
            keepOnly(s_aheadPage, m_page);
            keepOnly(s_aheadLevels, levels);
            keepOnly(s_aheadLevel, found);
            s_aheadFromID = m_fromID;
            s_aheadState = AheadState::Found;

            this->finish(found, LoadResult::Found);
            return;
        }

        // Everything here is beaten: try the next page
        m_pagesLeft -= 1;

        if (m_pagesLeft <= 0) {
            this->finish(nullptr, LoadResult::GaveUp);
            return;
        }

        auto next = m_page->getPageObject(m_page->m_page + 1);

        if (!next) {
            this->finish(nullptr, LoadResult::NoMore);
            return;
        }

        keepOnly(m_page, next);
        this->request();
    }

    void finish(GJGameLevel* level, LoadResult result) {
        if (m_finished) {
            return;
        }

        m_finished = true;
        this->detach();

        Done done = std::move(m_done);
        m_done = nullptr;

        // Stay alive while the callback runs
        this->retain();

        if (s_current == this) {
            keepOnly<NextPageLoader>(s_current, nullptr);
        }

        if (result == LoadResult::NoMore) {
            s_aheadFromID = m_fromID;
            s_aheadState = AheadState::NoMore;
        }

        if (done) {
            done(level, result);
        } else if (result == LoadResult::Found && level) {
            // Background search: preload the level and its songs
            log::info(
                "Next Level Button: the next level is on a later page, preloading level {}",
                level->m_levelID.value()
            );

            LevelPrefetcher::start(level);
        }

        this->release();
    }

    // ---------- Answers from the game ----------

    void onFinished(CCArray* levels, char const* key) {
        if (m_finished || !key || m_key != key) {
            return;
        }

        this->handleLevels(levels);
    }

    void onFailed() {
        if (m_finished) {
            return;
        }

        this->finish(nullptr, LoadResult::Failed);
    }

    void loadLevelsFinished(CCArray* levels, char const* key) override {
        this->onFinished(levels, key);
    }

    void loadLevelsFinished(CCArray* levels, char const* key, int) override {
        this->onFinished(levels, key);
    }

    void loadLevelsFailed(char const*) override {
        this->onFailed();
    }

    void loadLevelsFailed(char const*, int) override {
        this->onFailed();
    }
};

// ============================================================
//  The "next level" action (used by the buttons and the keys)
// ============================================================

// likeLevel: true on the level complete screen, false in the pause menu
void goToNextLevel(PlayLayer* playLayerPtr, bool likeLevel) {
    if (!playLayerPtr || !playLayerPtr->m_level) {
        return;
    }

    GJGameLevel* current = playLayerPtr->m_level;
    int currentID = current->m_levelID.value();

    if (!featureAllowed(current)) {
        return;
    }

    // Already waiting for a search
    if (auto running = NextPageLoader::current()) {
        if (running->m_done) {
            return;
        }
    }

    // 1. Like the level that was just beaten (once, if enabled)
    if (likeLevel && Mod::get()->getSettingValue<bool>("like-level")) {
        auto manager = GameLevelManager::sharedState();

        if (!manager->hasLikedItemFullCheck(LikeItemType::Level, currentID, 0)) {
            manager->likeItem(LikeItemType::Level, currentID, true, 0);
        }
    }

    // 2. Which list did the player come from?
    int index = findLevelIndex(s_levels, currentID);

    if (index < 0) {
        showMessage(
            "Next Level",
            "This level was not opened from a level list, so there is "
            "no list to continue. Open levels from a search or list "
            "page to use this button."
        );
        return;
    }

    Ref<PlayLayer> playLayer = playLayerPtr;

    // 3. Next unbeaten level on the same page?
    if (auto next = firstUnbeaten(s_levels, index + 1)) {
        openLevelPage(playLayer.data(), next);
        return;
    }

    // 4. The background search already has an answer
    if (s_aheadFromID == currentID) {
        if (s_aheadState == AheadState::Found && s_aheadLevel) {
            commitAhead();
            openLevelPage(playLayer.data(), s_aheadLevel);
            return;
        }

        if (s_aheadState == AheadState::NoMore) {
            showMessage(
                "No More Levels",
                "There are no more unbeaten levels in this list."
            );
            return;
        }
    }

    // A list we can't page through (for example Level Grind)
    if (!s_search) {
        showMessage(
            "Next Level",
            "There are no more unbeaten levels on this page of the list. "
            "This kind of list (for example Level Grind) can't be continued "
            "automatically: go back to the list and open its next page."
        );
        return;
    }

    // 5. Look through the following pages
    Ref<Notification> note = Notification::create(
        "Looking for the next level...",
        NotificationIcon::Loading,
        0.f
    );

    note->show();

    auto done = [playLayer, note](GJGameLevel* found, LoadResult result) {
        note->hide();

        if (result == LoadResult::Cancelled) {
            return;
        }

        PlayLayer* layer = playLayer.data();

        // The player already left this screen
        if (!layer || !layer->isRunning()) {
            return;
        }

        if (found) {
            commitAhead();
            openLevelPage(layer, found);
            return;
        }

        if (result == LoadResult::Failed) {
            showMessage(
                "Next Level",
                "Could not load the next page of the list. You may "
                "be offline, or the list may have ended."
            );
            return;
        }

        if (result == LoadResult::GaveUp) {
            showMessage(
                "Next Level",
                "No unbeaten level was found in the next 30 pages of the list."
            );
            return;
        }

        showMessage(
            "No More Levels",
            "There are no more unbeaten levels in this list."
        );
    };

    // The background search is still running: wait for it
    if (auto running = NextPageLoader::current()) {
        if (running->m_fromID == currentID) {
            running->attach(done);
            return;
        }
    }

    NextPageLoader::start(s_search, currentID, done, 30);
}

// ============================================================
//  When a level starts: find and preload the next one
// ============================================================

void prefetchNextLevel(GJGameLevel* current) {
    // Old results and searches belong to the previous level
    clearAhead();
    NextPageLoader::cancelCurrent();

    if (!current || !Mod::get()->getSettingValue<bool>("prefetch-next")) {
        return;
    }

    if (!featureAllowed(current)) {
        return;
    }

    int id = current->m_levelID.value();
    int index = findLevelIndex(s_levels, id);

    if (index < 0) {
        return;
    }

    // On the same page: preload it
    if (auto next = firstUnbeaten(s_levels, index + 1)) {
        LevelPrefetcher::start(next);
        return;
    }

    // On a later page: look for it quietly in the background
    if (s_search) {
        NextPageLoader::start(s_search, id, nullptr, 10);
    }
}

// ============================================================
//  Lists made by other mods (for example Level Grind)
// ============================================================

// All level cells below a node, in tree order
void collectCells(CCNode* node, std::vector<LevelCell*>& out) {
    auto children = node->getChildren();

    if (!children) {
        return;
    }

    for (auto child : CCArrayExt<CCNode*>(children)) {
        if (auto cell = typeinfo_cast<LevelCell*>(child)) {
            out.push_back(cell);
        } else {
            collectCells(child, out);
        }
    }
}

// Called when a level cell is clicked: remembers the levels shown next
// to it as "the list the player is in"
void captureCustomList(LevelCell* clicked) {
    // The game's own browser is remembered elsewhere (it can page)
    for (CCNode* parent = clicked->getParent(); parent; parent = parent->getParent()) {
        if (typeinfo_cast<LevelBrowserLayer*>(parent)) {
            return;
        }
    }

    // The nearest parent that holds several level cells is the list
    std::vector<LevelCell*> cells;
    CCNode* container = clicked->getParent();

    for (int depth = 0; container && depth < 8; depth++) {
        cells.clear();
        collectCells(container, cells);

        if (cells.size() >= 2) {
            break;
        }

        container = container->getParent();
    }

    if (cells.size() < 2) {
        return;
    }

    // Top to bottom, like on the screen
    std::stable_sort(
        cells.begin(),
        cells.end(),
        [](LevelCell* a, LevelCell* b) {
            return a->convertToWorldSpace(CCPoint(0.f, 0.f)).y >
                   b->convertToWorldSpace(CCPoint(0.f, 0.f)).y;
        }
    );

    auto array = CCArray::create();

    for (auto cell : cells) {
        if (cell->m_level) {
            array->addObject(cell->m_level);
        }
    }

    if (array->count() < 2) {
        return;
    }

    keepOnly(s_levels, array);
    keepOnly<GJSearchObject>(s_search, nullptr);
}

} // namespace

// ============================================================
//  Remember the list the player is browsing
// ============================================================

class $modify(NextLevelBrowserLayer, LevelBrowserLayer) {
    void setupLevelBrowser(CCArray* items) {
        LevelBrowserLayer::setupLevelBrowser(items);

        if (!items || items->count() == 0 || !m_searchObject) {
            return;
        }

        // Only lists of online levels are interesting
        auto first = typeinfo_cast<GJGameLevel*>(items->objectAtIndex(0));

        if (!first || first->m_levelID.value() <= 0) {
            return;
        }

        keepOnly(s_search, m_searchObject);
        keepOnly(s_levels, items);
    }
};

class $modify(NextLevelCell, LevelCell) {
    void onClick(CCObject* sender) {
        captureCustomList(this);
        LevelCell::onClick(sender);
    }
};

// ============================================================
//  When a level starts: preload the next one
// ============================================================

class $modify(NextLevelPlayLayer, PlayLayer) {
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        if (!PlayLayer::init(level, dontCreateObjects)) {
            return false;
        }

        prefetchNextLevel(level);

        return true;
    }
};

// ============================================================
//  The level page: opens the NEXT level instead of the one that
//  was just left, and starts levels (by itself or by a key)
// ============================================================

class $modify(NextLevelInfoLayer, LevelInfoLayer) {
    struct Fields {
        bool playWanted = false;
        float elapsed = 0.f;
        float sincePress = 10.f;
        int presses = 0;
    };

    bool init(GJGameLevel* level, bool challenge) {
        GJGameLevel* useLevel = level;
        Ref<GJGameLevel> target;
        bool autoPlay = false;

        if (level && jumpIsFor(level->m_levelID.value())) {
            // The game is about to show the page of the level that was just
            // left: build the page of the next level instead
            target = s_jumpTarget;
            autoPlay = s_jumpAutoPlay;
            clearJump();
            useLevel = target.data();
        } else if (level && autoPlayIsFor(level->m_levelID.value())) {
            autoPlay = true;
            s_autoPlayID = 0;
        }

        if (!LevelInfoLayer::init(useLevel, challenge)) {
            return false;
        }

        // The key that starts the level from this page
        this->addEventListener(
            KeybindSettingPressedEventV3(Mod::get(), "play-level-key"),
            [this](Keybind const&, bool down, bool repeat, double) {
                if (down && !repeat) {
                    this->onPlayKey();
                }
            }
        );

        if (autoPlay) {
            this->requestPlay();
        }

        return true;
    }

    void onEnterTransitionDidFinish() {
        LevelInfoLayer::onEnterTransitionDidFinish();

        if (!m_level) {
            return;
        }

        // Fallback: the game came back to an already existing page of the
        // level that was left. Replace it with the page of the next level.
        if (jumpIsFor(m_level->m_levelID.value())) {
            Ref<GJGameLevel> target = s_jumpTarget;

            if (s_jumpAutoPlay) {
                wantAutoPlay(target->m_levelID.value());
            } else {
                s_autoPlayID = 0;
            }

            clearJump();

            auto scene = LevelInfoLayer::scene(target.data(), false);

            if (scene) {
                CCDirector::sharedDirector()->replaceScene(
                    CCTransitionFade::create(0.5f, scene)
                );
            }
        }
    }

    // The play key was pressed on this page
    void onPlayKey() {
        if (!this->isRunning() || !m_level) {
            return;
        }

        if (!featureAllowed(m_level)) {
            return;
        }

        this->requestPlay();
    }

    // Wants to start the level as soon as it is possible
    void requestPlay() {
        if (m_fields->playWanted) {
            return;
        }

        m_fields->playWanted = true;
        m_fields->elapsed = 0.f;
        m_fields->sincePress = 10.f;
        m_fields->presses = 0;

        this->schedule(schedule_selector(NextLevelInfoLayer::playTick), 0.1f);
    }

    void stopPlayRequest() {
        this->unschedule(schedule_selector(NextLevelInfoLayer::playTick));
        m_fields->playWanted = false;
    }

    // Is the page ready to start the level?
    bool readyToPlay() {
        return m_level &&
               !m_level->m_levelString.empty() &&
               !m_isBusy &&
               m_enterTransitionFinished;
    }

    // Presses the real Play button of the page
    void pressPlay() {
        CCMenuItem* button = nullptr;

        if (m_playBtnMenu) {
            if (auto byID = m_playBtnMenu->getChildByID("play-button")) {
                button = typeinfo_cast<CCMenuItem*>(byID);
            }

            if (!button) {
                button = m_playBtnMenu->getChildByType<CCMenuItem>(0);
            }
        }

        if (button) {
            // A disabled button means the page is not ready yet
            if (button->isEnabled()) {
                button->activate();
            }

            return;
        }

        this->onPlay(nullptr);
    }

    // Runs every 0.1 s until the level has started
    void playTick(float dt) {
        m_fields->elapsed += dt;
        m_fields->sincePress += dt;

        if (m_fields->elapsed > 40.f || m_fields->presses >= 6) {
            log::warn("Next Level Button: could not start the level, giving up");
            this->stopPlayRequest();
            return;
        }

        if (!this->readyToPlay()) {
            return;
        }

        // The songs have to be here, otherwise the level starts without them
        if (!songsReady(m_level) && m_fields->elapsed < 25.f) {
            ensureLevelSongs(m_level);
            return;
        }

        // At most once per second (the game may refuse the first try)
        if (m_fields->sincePress < 1.f) {
            return;
        }

        m_fields->sincePress = 0.f;
        m_fields->presses += 1;

        log::info("Next Level Button: pressing Play (try {})", m_fields->presses);

        this->pressPlay();
    }
};

// ============================================================
//  The "next level" button on the level complete screen
// ============================================================

class $modify(NextLevelEndLayer, EndLevelLayer) {
    void customSetup() {
        EndLevelLayer::customSetup();

        if (!m_playLayer || !m_playLayer->m_level) {
            return;
        }

        GJGameLevel* current = m_playLayer->m_level;

        // Only for the levels the mod is meant for (online, rated)
        if (!featureAllowed(current)) {
            return;
        }

        int currentID = current->m_levelID.value();

        // A leftover search from an earlier level must not block this one
        NextPageLoader::cancelStale(currentID);

        // Make sure the next level and its songs are on the way
        if (Mod::get()->getSettingValue<bool>("prefetch-next")) {
            if (auto next = findNextTarget(currentID)) {
                LevelPrefetcher::start(next);
            }
        }

        // The key from the mod settings always works
        this->addEventListener(
            KeybindSettingPressedEventV3(Mod::get(), "next-level-key"),
            [this](Keybind const&, bool down, bool repeat, double) {
                if (down && !repeat) {
                    this->onNextLevel(nullptr);
                }
            }
        );

        std::string style = Mod::get()->getSettingValue<std::string>("button-style");

        // "None": no button at all, only the key
        if (style == "None") {
            return;
        }

        CCNode* menu = m_mainLayer ? m_mainLayer->getChildByID("button-menu") : nullptr;

        if (!menu) {
            return;
        }

        // The two big circle buttons: retry and exit
        auto retry = menu->getChildByID("retry-button");
        auto exitButton = menu->getChildByID("exit-button");

        if (!retry || !exitButton) {
            return;
        }

        CCMenuItemSpriteExtra* button = nullptr;

        if (style == "Text") {
            // Green rectangular button with text
            button = makeTextButton(
                "Next",
                90,
                this,
                menu_selector(NextLevelEndLayer::onNextLevel)
            );
        } else {
            // Round button, same size as the neighbouring buttons
            float size = visualWidth(retry);

            if (size < 20.f || size > 90.f) {
                size = 56.f;
            }

            button = makeIconButton(
                "GJ_playBtn2_001.png",
                size,
                this,
                menu_selector(NextLevelEndLayer::onNextLevel)
            );
        }

        if (!button) {
            // Fallback: a plain text button
            button = makeTextButton(
                "Next",
                90,
                this,
                menu_selector(NextLevelEndLayer::onNextLevel)
            );
        }

        if (!button) {
            return;
        }

        button->setID("next-level-button"_spr);

        // Exactly between the retry and exit buttons
        button->setPosition({
            (retry->getPositionX() + exitButton->getPositionX()) / 2.f,
            retry->getPositionY()
        });

        menu->addChild(button);
    }

    void onNextLevel(CCObject*) {
        goToNextLevel(m_playLayer, true);
    }
};

// ============================================================
//  The "next level" button in the pause menu
// ============================================================

class $modify(NextLevelPauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();

        auto playLayer = PlayLayer::get();

        if (!playLayer || !playLayer->m_level) {
            return;
        }

        // Only for the levels the mod is meant for (online, rated)
        if (!featureAllowed(playLayer->m_level)) {
            return;
        }

        // The pause key from the mod settings always works
        this->addEventListener(
            KeybindSettingPressedEventV3(Mod::get(), "pause-next-key"),
            [this](Keybind const&, bool down, bool repeat, double) {
                if (down && !repeat) {
                    this->onNextLevel(nullptr);
                }
            }
        );

        if (!Mod::get()->getSettingValue<bool>("pause-button")) {
            return;
        }

        // The column of small buttons on the left side
        CCNode* mainLayer = this->getChildByID("main-layer");
        CCNode* column = mainLayer ? mainLayer->getChildByID("left-button-menu") : nullptr;

        if (!column || !column->getLayout()) {
            return;
        }

        // Same size as the neighbouring buttons
        float size = 26.f;

        if (auto reference = column->getChildByIndex(0)) {
            float referenceWidth = visualWidth(reference);

            if (referenceWidth >= 16.f && referenceWidth <= 44.f) {
                size = referenceWidth;
            }
        }

        auto button = makeIconButton(
            "GJ_playBtn2_001.png",
            size,
            this,
            menu_selector(NextLevelPauseLayer::onNextLevel)
        );

        if (!button) {
            return;
        }

        button->setID("next-level-button"_spr);

        // The lowest z-order goes first = the top of the column
        column->addChild(button, -100);
        column->updateLayout();
    }

    void onNextLevel(CCObject*) {
        goToNextLevel(PlayLayer::get(), false);
    }
};
