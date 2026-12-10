#include <Geode/Geode.hpp>
#include <Geode/loader/ModEvent.hpp>
#include <Geode/loader/SettingV3.hpp>
#include <Geode/modify/EndLevelLayer.hpp>
#include <Geode/modify/LevelBrowserLayer.hpp>
#include <Geode/modify/LevelCell.hpp>
#include <Geode/modify/LevelInfoLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/ShareCommentLayer.hpp>
#include <Geode/ui/Notification.hpp>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <system_error>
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

// Runs a function once, after a delay
class DelayedCall : public CCObject {
public:
    std::function<void()> m_call;

    static void run(float seconds, std::function<void()> call) {
        auto delayed = new DelayedCall();
        delayed->m_call = std::move(call);

        CCDirector::sharedDirector()->getScheduler()->scheduleSelector(
            schedule_selector(DelayedCall::fire),
            delayed,
            seconds,
            0,
            0.f,
            false
        );
    }

    void fire(float) {
        CCDirector::sharedDirector()->getScheduler()->unscheduleSelector(
            schedule_selector(DelayedCall::fire),
            this
        );

        auto call = std::move(m_call);
        m_call = nullptr;

        if (call) {
            call();
        }

        this->release();
    }
};

// ============================================================
//  The list the player opened the current level from
// ============================================================

GJSearchObject* s_search = nullptr;   // null for lists we can't page through
CCArray* s_levels = nullptr;          // the levels of the current page
std::vector<int> s_listIDs;           // all level IDs of a level list (in order)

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
bool s_aheadIdMode = false;           // found by going through a level list
GJGameLevel* s_aheadLevel = nullptr;
GJSearchObject* s_aheadPage = nullptr;
CCArray* s_aheadLevels = nullptr;

void clearAhead() {
    s_aheadState = AheadState::None;
    s_aheadFromID = 0;
    s_aheadIdMode = false;
    keepOnly<GJGameLevel>(s_aheadLevel, nullptr);
    keepOnly<GJSearchObject>(s_aheadPage, nullptr);
    keepOnly<CCArray>(s_aheadLevels, nullptr);
}

// From now on the page of the found level is "the list the player is in"
void commitAhead() {
    if (s_aheadPage && s_aheadLevels) {
        if (s_aheadIdMode) {
            // Level lists are paged by their IDs, not by a search
            keepOnly<GJSearchObject>(s_search, nullptr);
        } else {
            keepOnly(s_search, s_aheadPage);
        }

        keepOnly(s_levels, s_aheadLevels);
    }
}

// ============================================================
//  Messages: only one at a time
// ============================================================

FLAlertLayer* s_message = nullptr;

void showMessage(char const* title, char const* text) {
    // A message is still on the screen: don't stack another one on it
    if (s_message && s_message->getParent()) {
        return;
    }

    auto layer = FLAlertLayer::create(title, text, "OK");

    if (!layer) {
        return;
    }

    keepOnly(s_message, layer);
    layer->show();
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

// Stars (or moons) of a level
int levelStars(GJGameLevel* level) {
    if (!level) {
        return 0;
    }

    int stars = level->m_stars.value();

    if (stars > 0) {
        return stars;
    }

    // A downloaded copy may miss the rating: look at the list entry
    int index = findLevelIndex(s_levels, level->m_levelID.value());

    if (index >= 0) {
        auto entry = typeinfo_cast<GJGameLevel*>(
            s_levels->objectAtIndex(static_cast<unsigned int>(index))
        );

        if (entry) {
            return entry->m_stars.value();
        }
    }

    return 0;
}

// A level is rated when it has stars (or moons)
bool isRated(GJGameLevel* level) {
    return levelStars(level) > 0;
}

// Should the mod's buttons and keys work for this level?
bool featureAllowed(GJGameLevel* level) {
    if (!level || level->m_levelID.value() <= 0) {
        return false;
    }

    return !ratedOnly() || isRated(level);
}

// Practice mode, a start position or a test run: not a real completion
bool isPracticeOrStartPos(PlayLayer* playLayer) {
    if (!playLayer) {
        return true;
    }

    return playLayer->m_isPracticeMode ||
           playLayer->m_isTestMode ||
           playLayer->m_startPosObject != nullptr;
}

// Can the Next action be used right now?
bool canUseNext(PlayLayer* playLayer) {
    return playLayer &&
           playLayer->m_level &&
           featureAllowed(playLayer->m_level) &&
           !isPracticeOrStartPos(playLayer);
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

// Can the list we are in be continued on later pages?
bool canPage() {
    return s_search != nullptr || !s_listIDs.empty();
}

// Level list: where the next part of the list starts (right after the
// last level of the current page)
size_t listStartIndex() {
    size_t start = 0;

    if (!s_levels) {
        return 0;
    }

    for (unsigned int i = 0; i < s_levels->count(); i++) {
        auto level = typeinfo_cast<GJGameLevel*>(s_levels->objectAtIndex(i));

        if (!level) {
            continue;
        }

        auto found = std::find(
            s_listIDs.begin(),
            s_listIDs.end(),
            level->m_levelID.value()
        );

        if (found != s_listIDs.end()) {
            start = std::max(
                start,
                static_cast<size_t>(found - s_listIDs.begin()) + 1
            );
        }
    }

    return start;
}

// The levels the server returned, put in the order of `order` (IDs)
CCArray* sortByIds(CCArray* levels, std::vector<int> const& order) {
    auto sorted = CCArray::create();

    for (int id : order) {
        int index = findLevelIndex(levels, id);

        if (index >= 0) {
            sorted->addObject(levels->objectAtIndex(static_cast<unsigned int>(index)));
        }
    }

    return sorted;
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

// Downloads custom songs reliably: it asks the game for them, listens to
// the game's answers, and asks again (a few times) if a song does not arrive
class SongPrefetcher : public CCObject, public MusicDownloadDelegate {
public:
    struct State {
        int attempts = 0;
        std::chrono::steady_clock::time_point added;
        std::chrono::steady_clock::time_point lastRequest;   // epoch = never
    };

    std::map<int, State> m_wanted;
    std::set<int> m_seen;     // songs that were on the disk at some moment
    bool m_ticking = false;

    static SongPrefetcher* get() {
        static SongPrefetcher* instance = nullptr;

        if (!instance) {
            // Lives as long as the game does
            instance = new SongPrefetcher();
            MusicDownloadManager::sharedState()->addMusicDownloadDelegate(instance);
        }

        return instance;
    }

    // The mod wants this song on the disk
    void want(int id) {
        if (id <= 0) {
            return;
        }

        auto music = MusicDownloadManager::sharedState();

        if (music->isSongDownloaded(id)) {
            m_seen.insert(id);
            return;
        }

        if (m_seen.count(id) > 0) {
            log::warn(
                "Next Level Button: song {} was on the disk earlier but is missing now",
                id
            );
            m_seen.erase(id);
        }

        auto found = m_wanted.find(id);

        if (found == m_wanted.end()) {
            State state;
            state.added = std::chrono::steady_clock::now();

            found = m_wanted.emplace(id, state).first;
            this->requestNow(id, found->second);
        }

        this->startTicking();
    }

    // Asks the game to get the song
    void requestNow(int id, State& state) {
        auto music = MusicDownloadManager::sharedState();

        state.lastRequest = std::chrono::steady_clock::now();
        state.attempts += 1;

        // The game is already busy with this song
        if (music->isRunningActionForSongID(id)) {
            log::info(
                "Next Level Button: song {} is already being handled by the game",
                id
            );
            return;
        }

        auto info = music->getSongInfoObject(id);

        if (info && !info->m_songUrl.empty()) {
            log::info(
                "Next Level Button: downloading song {} (try {})",
                id,
                state.attempts
            );
            music->downloadSong(id);
        } else {
            // No download link yet: ask for the song info first
            log::info(
                "Next Level Button: asking the game for the info of song {} (try {})",
                id,
                state.attempts
            );
            music->getSongInfo(id, true);
        }
    }

    void startTicking() {
        if (m_ticking) {
            return;
        }

        m_ticking = true;

        CCDirector::sharedDirector()->getScheduler()->scheduleSelector(
            schedule_selector(SongPrefetcher::tick),
            this,
            1.0f,
            false
        );
    }

    void stopTicking() {
        if (!m_ticking) {
            return;
        }

        m_ticking = false;

        CCDirector::sharedDirector()->getScheduler()->unscheduleSelector(
            schedule_selector(SongPrefetcher::tick),
            this
        );
    }

    // Once a second: check the wanted songs and ask again if needed
    void tick(float) {
        auto music = MusicDownloadManager::sharedState();
        auto now = std::chrono::steady_clock::now();

        for (auto it = m_wanted.begin(); it != m_wanted.end();) {
            int id = it->first;
            State& state = it->second;

            if (music->isSongDownloaded(id)) {
                log::info("Next Level Button: song {} is on the disk", id);
                m_seen.insert(id);
                it = m_wanted.erase(it);
                continue;
            }

            if (state.attempts >= 8 ||
                now - state.added > std::chrono::seconds(120)) {
                log::warn("Next Level Button: giving up on song {}", id);
                it = m_wanted.erase(it);
                continue;
            }

            if (now - state.lastRequest > std::chrono::seconds(10)) {
                this->requestNow(id, state);
            }

            ++it;
        }

        if (m_wanted.empty()) {
            this->stopTicking();
        }
    }

    // ---------- Answers from the game ----------

    void loadSongInfoFinished(SongInfoObject* object) override {
        if (!object) {
            return;
        }

        auto found = m_wanted.find(object->m_songID);

        if (found == m_wanted.end()) {
            return;
        }

        log::info("Next Level Button: got the info of song {}", object->m_songID);

        // Ask again at the next tick (now the download link is known)
        found->second.lastRequest = std::chrono::steady_clock::time_point{};
    }

    void loadSongInfoFailed(int id, GJSongError error) override {
        auto found = m_wanted.find(id);

        if (found == m_wanted.end()) {
            return;
        }

        log::warn(
            "Next Level Button: could not get the info of song {} (error {})",
            id,
            static_cast<int>(error)
        );

        found->second.lastRequest = std::chrono::steady_clock::time_point{};
    }

    void downloadSongStarted(int id) override {
        if (m_wanted.count(id) > 0) {
            log::info("Next Level Button: the download of song {} started", id);
        }
    }

    void downloadSongFinished(int id) override {
        if (m_wanted.count(id) > 0) {
            log::info("Next Level Button: song {} finished downloading", id);
            m_seen.insert(id);
        }
    }

    void downloadSongFailed(int id, GJSongError error) override {
        auto found = m_wanted.find(id);

        if (found == m_wanted.end()) {
            return;
        }

        log::warn(
            "Next Level Button: the download of song {} failed (error {})",
            id,
            static_cast<int>(error)
        );

        found->second.lastRequest = std::chrono::steady_clock::time_point{};
    }
};

// Wants a custom song on the disk
void prefetchSong(int songID) {
    SongPrefetcher::get()->want(songID);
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

    // Level lists: levels are asked for by their IDs, ten at a time
    bool m_idMode = false;
    std::vector<int> m_ids;
    size_t m_nextIdIndex = 0;
    std::vector<int> m_chunk;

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

    // Starts with the page that comes right after `lastPage` (a normal
    // list), or - if `ids` is not empty - with the levels of a level list
    // that come from position `startIndex`.
    // An empty `done` means: search quietly in the background.
    static void start(
        GJSearchObject* lastPage,
        std::vector<int> ids,
        size_t startIndex,
        int fromID,
        Done done,
        int maxPages
    ) {
        // Only one search at a time
        cancelCurrent();

        bool idMode = !ids.empty();

        if (!idMode && !lastPage) {
            if (done) {
                done(nullptr, LoadResult::NoMore);
            }

            return;
        }

        auto loader = new NextPageLoader();
        loader->m_fromID = fromID;
        loader->m_pagesLeft = maxPages;
        loader->m_idMode = idMode;

        if (idMode) {
            loader->m_ids = std::move(ids);
            loader->m_nextIdIndex = startIndex;
        } else {
            keepOnly(loader->m_page, lastPage);
        }

        auto firstPage = loader->nextPageObject();

        if (!firstPage) {
            loader->release();

            if (done) {
                done(nullptr, LoadResult::NoMore);
            }

            return;
        }

        loader->m_done = std::move(done);

        keepOnly(loader->m_page, firstPage);
        keepOnly(s_current, loader);
        loader->release();

        loader->request();
    }

    // The next page to ask the game for (null when there is none)
    GJSearchObject* nextPageObject() {
        if (!m_idMode) {
            return m_page ? m_page->getPageObject(m_page->m_page + 1) : nullptr;
        }

        auto stats = GameStatsManager::sharedState();

        m_chunk.clear();

        while (m_nextIdIndex < m_ids.size() && m_chunk.size() < 10) {
            int id = m_ids[m_nextIdIndex];
            m_nextIdIndex++;

            if (id > 0 && !stats->hasCompletedOnlineLevel(id)) {
                m_chunk.push_back(id);
            }
        }

        if (m_chunk.empty()) {
            return nullptr;
        }

        std::string query;

        for (size_t i = 0; i < m_chunk.size(); i++) {
            if (i > 0) {
                query += ",";
            }

            query += std::to_string(m_chunk[i]);
        }

        return GJSearchObject::create(SearchType::Type19, query);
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

        if (m_idMode) {
            // Back into the order of the level list
            levels = sortByIds(levels, m_chunk);
        } else if (!levels || levels->count() == 0) {
            // Empty page: the list has ended
            this->finish(nullptr, LoadResult::NoMore);
            return;
        }

        if (levels->count() > 0) {
            if (auto found = firstUnbeaten(levels, 0)) {
                // Remember the result (it is "committed" when the player jumps)
                keepOnly(s_aheadPage, m_page);
                keepOnly(s_aheadLevels, levels);
                keepOnly(s_aheadLevel, found);
                s_aheadFromID = m_fromID;
                s_aheadIdMode = m_idMode;
                s_aheadState = AheadState::Found;

                this->finish(found, LoadResult::Found);
                return;
            }
        }

        // Everything here is beaten: try the next page
        m_pagesLeft -= 1;

        if (m_pagesLeft <= 0) {
            this->finish(nullptr, LoadResult::GaveUp);
            return;
        }

        auto next = this->nextPageObject();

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

// Starts a search for the level after the current page (normal list or
// level list, whichever the player is in)
void startPageSearch(int fromID, NextPageLoader::Done done, int maxPages) {
    if (!s_listIDs.empty()) {
        NextPageLoader::start(
            nullptr,
            s_listIDs,
            listStartIndex(),
            fromID,
            std::move(done),
            maxPages
        );
    } else {
        NextPageLoader::start(
            s_search,
            std::vector<int>{},
            0,
            fromID,
            std::move(done),
            maxPages
        );
    }
}

// ============================================================
//  Likes and difficulty votes
// ============================================================

void likeAndRate(GJGameLevel* level) {
    auto manager = GameLevelManager::sharedState();
    int id = level->m_levelID.value();

    if (Mod::get()->getSettingValue<bool>("like-level")) {
        if (!manager->hasLikedItemFullCheck(LikeItemType::Level, id, 0)) {
            manager->likeItem(LikeItemType::Level, id, true, 0);
        }
    }

    if (Mod::get()->getSettingValue<bool>("rate-level")) {
        if (!manager->hasRatedLevelStars(id)) {
            static std::mt19937 generator{std::random_device{}()};
            std::uniform_int_distribution<int> distribution(1, 10);

            int rating = distribution(generator);

            log::info("Next Level Button: rating level {} with {}", id, rating);

            manager->rateStars(id, rating);
        }
    }
}

// ============================================================
//  Auto comment
// ============================================================

ShareCommentLayer* s_commentLayer = nullptr;   // the invisible comment window
std::function<void()> s_afterComment;          // what to do after the comment

// The comment text the player wrote in the editor
std::string savedCommentText() {
    return Mod::get()->getSavedValue<std::string>("comment-text", "gg");
}

void replaceAll(std::string& text, std::string const& from, std::string const& to) {
    if (from.empty()) {
        return;
    }

    size_t position = 0;

    while ((position = text.find(from, position)) != std::string::npos) {
        text.replace(position, from.size(), to);
        position += to.size();
    }
}

// Replaces {name} and [name] in a text
void replaceToken(std::string& text, std::string const& name, std::string const& value) {
    replaceAll(text, "{" + name + "}", value);
    replaceAll(text, "[" + name + "]", value);
}

// Cuts a UTF-8 text to at most `maxChars` characters
std::string truncateUtf8(std::string const& text, size_t maxChars) {
    size_t chars = 0;

    for (size_t i = 0; i < text.size(); i++) {
        // A byte that is not a continuation byte starts a new character
        if ((static_cast<unsigned char>(text[i]) & 0xC0) != 0x80) {
            if (chars == maxChars) {
                return text.substr(0, i);
            }

            chars++;
        }
    }

    return text;
}

// The saved comment with the placeholders filled in
std::string buildCommentText(GJGameLevel* level) {
    std::string text = savedCommentText();

    auto stats = GameStatsManager::sharedState();

    replaceToken(text, "stars", std::to_string(levelStars(level)));
    replaceToken(text, "mystars", std::to_string(stats->getStat("6")));
    replaceToken(text, "mymoons", std::to_string(stats->getStat("28")));
    replaceToken(text, "name", level->m_levelName);
    replaceToken(text, "id", std::to_string(level->m_levelID.value()));

    // Remove spaces at both ends
    auto begin = text.find_first_not_of(" \t\r\n");

    if (begin == std::string::npos) {
        return "";
    }

    auto end = text.find_last_not_of(" \t\r\n");

    return truncateUtf8(text.substr(begin, end - begin + 1), 100);
}

// The comment is over (posted, failed or timed out): go on
void finishComment() {
    auto next = std::move(s_afterComment);
    s_afterComment = nullptr;

    // The window itself is released later (see startComment)
    s_commentLayer = nullptr;

    if (next) {
        next();
    }
}

// Posts the comment using the game's own comment window (it is never
// shown). Returns false if no comment is going to be posted. `then` is
// called when the comment is done.
bool startComment(GJGameLevel* level, std::function<void()> then) {
    if (!Mod::get()->getSettingValue<bool>("auto-comment")) {
        return false;
    }

    std::string text = buildCommentText(level);

    if (text.empty()) {
        return false;
    }

    int id = level->m_levelID.value();

    auto layer = ShareCommentLayer::create("Comment", 100, CommentType::Level, id, "");

    if (!layer || !layer->m_commentInput) {
        return false;
    }

    layer->retain();
    s_commentLayer = layer;
    s_afterComment = std::move(then);

    layer->m_commentInput->setString(text);
    layer->m_percentEnabled = true;
    layer->m_percent = 100;
    layer->updatePercentLabel();

    log::info("Next Level Button: posting a comment on level {}: {}", id, text);

    // The same as pressing the "Post" button
    layer->onShare(nullptr);

    bool uploadStarted = layer->m_uploadPopup != nullptr;

    // The window and its "uploading" popup stay alive for a while, because
    // the game may still talk to them after the player left the level
    Ref<UploadActionPopup> popup = layer->m_uploadPopup;

    DelayedCall::run(60.f, [layer, popup]() {
        layer->release();
    });

    if (!uploadStarted) {
        log::warn("Next Level Button: the game did not show an upload popup");
    }

    // If the game never answers, go on anyway
    DelayedCall::run(uploadStarted ? 12.f : 3.f, [layer]() {
        if (s_commentLayer == layer) {
            log::warn("Next Level Button: the comment did not get an answer in time");
            finishComment();
        }
    });

    return true;
}

// Called by the hooks below when the game answered about an upload
void onCommentLayerAnswered(ShareCommentLayer* layer, char const* what, int response) {
    if (layer && layer == s_commentLayer) {
        log::info("Next Level Button: the comment {} (response {})", what, response);
        finishComment();
    }
}

// ---------- The comment editor (in the mod settings) ----------

// Opens the game's own comment window; "Post" saves the text instead
// of posting it
void openCommentEditor() {
    auto layer = ShareCommentLayer::create(
        "Auto comment",
        100,
        CommentType::Level,
        0,
        "Press Post to save. {stars} {mystars} {mymoons} {name} {id}"
    );

    if (!layer) {
        return;
    }

    layer->setID("comment-editor"_spr);

    if (layer->m_commentInput) {
        layer->m_commentInput->setString(savedCommentText());
    }

    layer->show();
}

void saveEditedComment(ShareCommentLayer* layer) {
    if (!layer || !layer->m_commentInput) {
        return;
    }

    std::string text = layer->m_commentInput->getString();

    Mod::get()->setSavedValue<std::string>("comment-text", text);

    Notification::create("Auto comment saved", NotificationIcon::Success)->show();
}

// ============================================================
//  Deleting the level / its music after it was beaten
// ============================================================

int s_completedID = 0;   // the last level that was beaten in a normal run

void removeSongFile(int songID) {
    auto music = MusicDownloadManager::sharedState();
    std::string path = music->pathForSong(songID);

    if (path.empty()) {
        return;
    }

    std::u8string utf8(reinterpret_cast<char8_t const*>(path.data()), path.size());
    std::error_code error;

    bool removed = std::filesystem::remove(std::filesystem::path(utf8), error);

    if (error) {
        log::warn(
            "Next Level Button: could not delete song {}: {}",
            songID,
            error.message()
        );
    } else if (removed) {
        log::info("Next Level Button: deleted song {}", songID);
    }
}

void deleteDownloadedLevel(int levelID) {
    auto manager = GameLevelManager::sharedState();

    if (!manager->hasDownloadedLevel(levelID)) {
        return;
    }

    if (auto saved = manager->getSavedLevel(levelID)) {
        log::info("Next Level Button: deleting level {} from the downloaded levels", levelID);
        manager->deleteLevel(saved);
    }
}

// Called when the player leaves a level (any way)
void handleLeavingLevel(PlayLayer* playLayer) {
    if (!playLayer || !playLayer->m_level) {
        return;
    }

    GJGameLevel* level = playLayer->m_level;
    int id = level->m_levelID.value();

    // Only for levels that were really beaten
    if (id <= 0 || s_completedID != id) {
        return;
    }

    s_completedID = 0;

    bool removeLevel = Mod::get()->getSettingValue<bool>("delete-level");
    bool removeMusic = Mod::get()->getSettingValue<bool>("delete-music");

    if (!removeLevel && !removeMusic) {
        return;
    }

    // Songs of this level
    std::vector<int> songs;

    if (removeMusic) {
        if (level->m_songID > 0) {
            songs.push_back(level->m_songID);
        }

        for (int song : parseNumbers(level->m_songIDs)) {
            if (song > 0) {
                songs.push_back(song);
            }
        }
    }

    // Songs that the next level needs must stay
    std::set<int> keep;

    if (s_jumpTarget) {
        if (s_jumpTarget->m_songID > 0) {
            keep.insert(s_jumpTarget->m_songID);
        }

        for (int song : parseNumbers(s_jumpTarget->m_songIDs)) {
            keep.insert(song);
        }
    }

    // A moment later, when the level is no longer in use
    DelayedCall::run(2.5f, [id, removeLevel, songs, keep]() {
        if (removeLevel) {
            deleteDownloadedLevel(id);
        }

        auto& wanted = SongPrefetcher::get()->m_wanted;

        for (int song : songs) {
            if (keep.count(song) > 0 || wanted.count(song) > 0) {
                continue;
            }

            removeSongFile(song);
        }
    });
}

// ============================================================
//  The "next level" action (used by the buttons and the keys)
// ============================================================

// Finds the next level and goes there
void navigateToNext(PlayLayer* playLayerPtr) {
    if (!playLayerPtr || !playLayerPtr->m_level) {
        return;
    }

    int currentID = playLayerPtr->m_level->m_levelID.value();

    // Which list did the player come from?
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

    // 1. Next unbeaten level on the same page?
    if (auto next = firstUnbeaten(s_levels, index + 1)) {
        openLevelPage(playLayer.data(), next);
        return;
    }

    // 2. The background search already has an answer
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
    if (!canPage()) {
        showMessage(
            "Next Level",
            "There are no more unbeaten levels on this page of the list. "
            "This kind of list (for example Level Grind) can't be continued "
            "automatically: go back to the list and open its next page."
        );
        return;
    }

    // 3. Look through the following pages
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

    startPageSearch(currentID, done, 30);
}

// completed: true on the level complete screen, false in the pause menu
void goToNextLevel(PlayLayer* playLayerPtr, bool completed) {
    if (!canUseNext(playLayerPtr)) {
        return;
    }

    // Busy: a comment is being posted
    if (s_commentLayer) {
        return;
    }

    // Busy: waiting for a search
    if (auto running = NextPageLoader::current()) {
        if (running->m_done) {
            return;
        }
    }

    GJGameLevel* current = playLayerPtr->m_level;
    Ref<PlayLayer> playLayer = playLayerPtr;

    if (completed) {
        // Like and vote (these only send a request)
        likeAndRate(current);

        // The comment is posted first, then the player moves on
        bool commenting = startComment(current, [playLayer]() {
            PlayLayer* layer = playLayer.data();

            if (layer && layer->isRunning()) {
                navigateToNext(layer);
            }
        });

        if (commenting) {
            return;
        }
    }

    navigateToNext(playLayerPtr);
}

// ============================================================
//  When a level starts: find and preload the next one
// ============================================================

void prefetchNextLevel(GJGameLevel* current) {
    if (!current || !Mod::get()->getSettingValue<bool>("prefetch-next")) {
        return;
    }

    if (!featureAllowed(current)) {
        return;
    }

    int id = current->m_levelID.value();

    // Results and searches of other levels are outdated
    if (s_aheadFromID != id) {
        clearAhead();
    }

    NextPageLoader::cancelStale(id);

    int index = findLevelIndex(s_levels, id);

    if (index < 0) {
        return;
    }

    // On the same page: preload it
    if (auto next = firstUnbeaten(s_levels, index + 1)) {
        LevelPrefetcher::start(next);
        return;
    }

    // Found earlier by the background search
    if (s_aheadFromID == id) {
        if (s_aheadState == AheadState::Found && s_aheadLevel) {
            LevelPrefetcher::start(s_aheadLevel);
            return;
        }

        if (s_aheadState == AheadState::NoMore) {
            return;
        }
    }

    // Already searching for this level
    if (auto running = NextPageLoader::current()) {
        if (running->m_fromID == id) {
            return;
        }
    }

    // On a later page: look for it quietly in the background
    if (canPage()) {
        startPageSearch(id, nullptr, 10);
    }
}

// ============================================================
//  Lists made by other mods (and level lists)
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

// Called when a level cell is clicked: if the list is not remembered yet,
// remembers the levels shown next to the clicked one
void captureCustomList(LevelCell* clicked) {
    if (!clicked->m_level) {
        return;
    }

    // Already remembered by the game's own browser hook
    if (findLevelIndex(s_levels, clicked->m_level->m_levelID.value()) >= 0) {
        return;
    }

    // Is this a level list? Then we also know all its level IDs
    LevelListLayer* listLayer = nullptr;

    for (CCNode* parent = clicked->getParent(); parent; parent = parent->getParent()) {
        if (auto found = typeinfo_cast<LevelListLayer*>(parent)) {
            listLayer = found;
            break;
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

    s_listIDs.clear();

    if (listLayer && listLayer->m_levelList) {
        s_listIDs = listLayer->m_levelList->m_levels;
    }
}

} // namespace

// ============================================================
//  Remember the list the player is browsing
// ============================================================

class $modify(NextLevelBrowserLayer, LevelBrowserLayer) {
    void setupLevelBrowser(CCArray* items) {
        LevelBrowserLayer::setupLevelBrowser(items);

        if (!items || items->count() == 0) {
            return;
        }

        // Only lists of online levels are interesting
        auto first = typeinfo_cast<GJGameLevel*>(items->objectAtIndex(0));

        if (!first || first->m_levelID.value() <= 0) {
            return;
        }

        // A level list (the game's "lists" feature)
        if (auto listLayer = typeinfo_cast<LevelListLayer*>(this)) {
            keepOnly<GJSearchObject>(s_search, nullptr);
            keepOnly(s_levels, items);

            s_listIDs.clear();

            if (listLayer->m_levelList) {
                s_listIDs = listLayer->m_levelList->m_levels;
            }

            return;
        }

        if (!m_searchObject) {
            return;
        }

        keepOnly(s_search, m_searchObject);
        keepOnly(s_levels, items);
        s_listIDs.clear();
    }
};

class $modify(NextLevelCell, LevelCell) {
    void onClick(CCObject* sender) {
        captureCustomList(this);
        LevelCell::onClick(sender);
    }
};

// ============================================================
//  The comment window: the editor, and the answers about uploads
// ============================================================

class $modify(NextLevelShareComment, ShareCommentLayer) {
    // In the editor "Post" saves the text instead of posting it
    void onShare(CCObject* sender) {
        if (this->getID() == "comment-editor"_spr) {
            saveEditedComment(this);
            this->onClose(nullptr);
            return;
        }

        ShareCommentLayer::onShare(sender);
    }

    void uploadActionFinished(int id, int response) {
        ShareCommentLayer::uploadActionFinished(id, response);
        onCommentLayerAnswered(this, "was posted", response);
    }

    void uploadActionFailed(int id, int response) {
        ShareCommentLayer::uploadActionFailed(id, response);
        onCommentLayerAnswered(this, "failed", response);
    }
};

// ============================================================
//  When a level starts / is left
// ============================================================

class $modify(NextLevelPlayLayer, PlayLayer) {
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        if (!PlayLayer::init(level, dontCreateObjects)) {
            return false;
        }

        s_completedID = 0;

        prefetchNextLevel(level);

        return true;
    }

    void onQuit() {
        handleLeavingLevel(this);
        PlayLayer::onQuit();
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

        // Practice mode / start position: not a real completion, no button
        if (isPracticeOrStartPos(m_playLayer)) {
            return;
        }

        int currentID = current->m_levelID.value();

        // This level was really beaten (used for deleting it afterwards)
        s_completedID = currentID;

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

        // Practice mode / start position: no button, no key
        if (isPracticeOrStartPos(playLayer)) {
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

// ============================================================
//  A setting with a button that opens the comment editor
// ============================================================

class CommentEditorSetting : public SettingV3 {
public:
    static Result<std::shared_ptr<SettingV3>> parse(
        std::string key,
        std::string modID,
        matjson::Value const& json
    ) {
        auto setting = std::make_shared<CommentEditorSetting>();

        auto result = setting->parseBaseProperties(key, modID, json);

        if (result.isErr()) {
            return geode::Err(result.unwrapErr());
        }

        return geode::Ok(std::static_pointer_cast<SettingV3>(setting));
    }

    // This setting has no value of its own (the text is saved separately)
    bool load(matjson::Value const&) override {
        return true;
    }

    bool save(matjson::Value&) const override {
        return true;
    }

    bool isDefaultValue() const override {
        return true;
    }

    void reset() override {}

    SettingNodeV3* createNode(float width) override;
};

class CommentEditorNode : public SettingNodeV3 {
protected:
    CCMenuItemSpriteExtra* m_button = nullptr;

    bool init(std::shared_ptr<CommentEditorSetting> setting, float width) {
        if (!SettingNodeV3::init(setting, width)) {
            return false;
        }

        auto sprite = ButtonSprite::create(
            "Edit",
            50,
            true,
            "bigFont.fnt",
            "GJ_button_01.png",
            26.f,
            0.6f
        );

        if (!sprite) {
            return false;
        }

        m_button = CCMenuItemSpriteExtra::create(
            sprite,
            this,
            menu_selector(CommentEditorNode::onEdit)
        );

        this->getButtonMenu()->addChild(m_button);
        this->getButtonMenu()->updateLayout();

        this->updateState(nullptr);

        return true;
    }

    void updateState(CCNode* invoker) override {
        SettingNodeV3::updateState(invoker);

        if (m_button) {
            m_button->setEnabled(this->getSetting()->shouldEnable());
        }
    }

    void onEdit(CCObject*) {
        openCommentEditor();
    }

    void onCommit() override {}

    void onResetToDefault() override {}

public:
    bool hasUncommittedChanges() const override {
        return false;
    }

    bool hasNonDefaultValue() const override {
        return false;
    }

    static CommentEditorNode* create(
        std::shared_ptr<CommentEditorSetting> setting,
        float width
    ) {
        auto ret = new CommentEditorNode();

        if (ret->init(std::move(setting), width)) {
            ret->autorelease();
            return ret;
        }

        delete ret;
        return nullptr;
    }
};

SettingNodeV3* CommentEditorSetting::createNode(float width) {
    return CommentEditorNode::create(
        std::static_pointer_cast<CommentEditorSetting>(this->shared_from_this()),
        width
    );
}

$on_mod(Loaded) {
    (void)Mod::get()->registerCustomSettingType(
        "comment-editor",
        &CommentEditorSetting::parse
    );
}
