// Runs the game on its own save files, so the real save is never read or written.
//
// Three rules keep the real save safe:
//  1. A copy is made before anything else. No copy, no guest save.
//  2. Every save file the game opens gets the prefix "guest_", at the lowest level.
//  3. Signing in and cloud backup are blocked, so guest progress cannot reach the real account.

#include "GuestSave.hpp"
#include "SaveFiles.hpp"

#include <fstream>

#include <Geode/Geode.hpp>
#include <Geode/modify/DS_Dictionary.hpp>
#include <Geode/modify/GJAccountManager.hpp>
#include <Geode/modify/GameLevelManager.hpp>
#include <Geode/modify/LevelEditorLayer.hpp>
#include <Geode/modify/LocalLevelManager.hpp>
#include <Geode/modify/MenuLayer.hpp>

using namespace geode::prelude;

namespace {
    bool g_active = false;
    std::string g_problem;
    savefiles::Fingerprint g_realSave;

    savefiles::fs::path realFolder() {
        return savefiles::fs::path(dirs::getSaveDir().string());
    }

    // Exists only between the start of the game and the main menu. If it is still there at the
    // next start, the last start did not get that far.
    savefiles::fs::path startMarker() {
        return savefiles::fs::path(Mod::get()->getSaveDir().string()) / "starting";
    }

    void blocked(char const* what) {
        FLAlertLayer::create(
            "Guest save",
            fmt::format(
                "{} is blocked on the <cy>guest save</c>, to protect your real account.\n"
                "Turn off <cg>Guest save</c> in the TurboDash Extreme settings and restart.", what
            ),
            "OK"
        )->show();
    }
}

bool guest::active() {
    return g_active;
}

$on_mod(Loaded) {
    if (!Mod::get()->getSettingValue<bool>("guest-save")) return;

    std::error_code ec;
    if (savefiles::fs::exists(startMarker(), ec)) {
        savefiles::fs::remove(startMarker(), ec);
        Mod::get()->setSettingValue<bool>("guest-save", false);
        g_problem = "The game did not reach the menu last time, so <cy>Guest save</c> was turned off. "
                    "You are on your <cg>real save</c>.";
        return;
    }

    // The switch must happen before the game reads its save. Otherwise the real save would
    // already be in memory, so do nothing at all.
    if (Loader::get()->getLoadingState() != Loader::LoadingState::EarlyMods) {
        g_problem = "Close the game completely and open it again to use the guest save.";
        return;
    }
    auto folder = realFolder();
    auto backups = savefiles::fs::path(Mod::get()->getSaveDir().string());
    g_realSave = savefiles::fingerprint(folder);
    bool ok = savefiles::backup(folder, backups / "real-save-latest");
    if (ok && !savefiles::fs::exists(backups / "real-save-first", ec)) {
        ok = savefiles::backup(folder, backups / "real-save-first");
    }
    if (!ok) {
        g_problem = "Your real save could not be copied first, so the guest save stayed off.";
        log::error("{}", g_problem);
        return;
    }
    std::ofstream(startMarker()) << "1";
    g_active = true;
    log::info("Guest save active, {} real files copied", g_realSave.size());
}

// ---------------------------------------------------------------- file names

// The gate every save file passes through, whoever asks for it.
class $modify(TDSaveFile, DS_Dictionary) {
    bool loadRootSubDictFromCompressedFile(char const* name, bool a) {
        if (!g_active) return DS_Dictionary::loadRootSubDictFromCompressedFile(name, a);
        return DS_Dictionary::loadRootSubDictFromCompressedFile(savefiles::guestName(name).c_str(), a);
    }
    bool saveRootSubDictToCompressedFile(char const* name, bool a) {
        if (!g_active) return DS_Dictionary::saveRootSubDictToCompressedFile(name, a);
        return DS_Dictionary::saveRootSubDictToCompressedFile(savefiles::guestName(name).c_str(), a);
    }
    bool loadRootSubDictFromFile(char const* name) {
        if (!g_active) return DS_Dictionary::loadRootSubDictFromFile(name);
        return DS_Dictionary::loadRootSubDictFromFile(savefiles::guestName(name).c_str());
    }
    bool saveRootSubDictToFile(char const* name) {
        if (!g_active) return DS_Dictionary::saveRootSubDictToFile(name);
        return DS_Dictionary::saveRootSubDictToFile(savefiles::guestName(name).c_str());
    }
    static void copyFile(char const* from, char const* to) {
        if (!g_active) return DS_Dictionary::copyFile(from, to);
        DS_Dictionary::copyFile(savefiles::guestName(from).c_str(), savefiles::guestName(to).c_str());
    }
};

// Editor auto-saves share one folder, so the guest neither writes nor collects them.
class $modify(TDLocalLevels, LocalLevelManager) {
    bool tryRecoverAutoSaves() {
        return g_active ? false : LocalLevelManager::tryRecoverAutoSaves();
    }
};

class $modify(TDEditorAutoSave, LevelEditorLayer) {
    bool canAutoSave() {
        return g_active ? false : LevelEditorLayer::canAutoSave();
    }
};

// ---------------------------------------------------------------- the real account

class $modify(TDAccount, GJAccountManager) {
    void loginAccount(std::string name, std::string password) {
        if (!g_active) return GJAccountManager::loginAccount(name, password);
        if (m_accountLoginDelegate) m_accountLoginDelegate->loginAccountFailed(static_cast<AccountError>(-1));
        blocked("Signing in");
    }
    void linkToAccount(std::string name, std::string password, int account, int user) {
        if (!g_active) GJAccountManager::linkToAccount(name, password, account, user);
    }
    bool backupAccount(std::string url) {
        if (!g_active) return GJAccountManager::backupAccount(url);
        blocked("Cloud backup");
        return false;
    }
    bool syncAccount(std::string url) {
        if (!g_active) return GJAccountManager::syncAccount(url);
        blocked("Cloud loading");
        return false;
    }
};

// Nothing played on the guest save is sent to the leaderboards.
class $modify(TDScores, GameLevelManager) {
    void updateUserScore() {
        if (!g_active) GameLevelManager::updateUserScore();
    }
    void submitUserInfo() {
        if (!g_active) GameLevelManager::submitUserInfo();
    }
};

// ---------------------------------------------------------------- tell the player

class $modify(TDMenu, MenuLayer) {
    bool init() {
        if (!MenuLayer::init()) return false;
        std::error_code ec;
        savefiles::fs::remove(startMarker(), ec);

        if (g_active) {
            auto label = CCLabelBMFont::create("GUEST SAVE", "bigFont.fnt");
            label->setScale(0.4f);
            label->setColor({ 255, 200, 60 });
            label->setAnchorPoint({ 0.5f, 1.f });
            label->setPosition({ CCDirector::sharedDirector()->getWinSize().width / 2, 318.f });
            label->setID("guest-label"_spr);
            this->addChild(label, 100);
        }

        std::string text = g_problem;
        g_problem.clear();
        if (g_active && savefiles::fingerprint(realFolder()) != g_realSave) {
            text = "<cr>Your real save files changed</c> while the guest save was on. Close the game and "
                   "tell Claude. A copy is in the TurboDash Extreme save folder, in <cy>real-save-latest</c>.";
        }
        else if (g_active && !Mod::get()->getSavedValue<bool>("guest-explained", false)) {
            Mod::get()->setSavedValue("guest-explained", true);
            text = "You are on an <cy>empty guest save</c>. Your real save is <cg>untouched and copied</c>.\n"
                   "To go back: turn off <cg>Guest save</c> in the mod settings and restart.";
        }
        if (!text.empty()) {
            // The menu is not on screen yet during init.
            this->runAction(CCSequence::create(
                CCDelayTime::create(0.5f),
                CallFuncExt::create([text] { FLAlertLayer::create("TurboDash Extreme", text, "OK")->show(); }),
                nullptr
            ));
        }
        return true;
    }
};
