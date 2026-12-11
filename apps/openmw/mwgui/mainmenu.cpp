#include "mainmenu.hpp"

#include <algorithm>

#include <MyGUI_Gui.h>
#include <MyGUI_Button.h>
#include <MyGUI_InputManager.h>
#include <MyGUI_RenderManager.h>
#include <MyGUI_TextBox.h>

#include <components/misc/frameratelimiter.hpp>
#include <components/settings/values.hpp>
#include <components/vfs/manager.hpp>
#include <components/vfs/pathutil.hpp>
#include <components/widgets/box.hpp>
#include <components/widgets/imagebutton.hpp>

#include "../mwbase/environment.hpp"
#include "../mwbase/statemanager.hpp"
#include "../mwbase/windowmanager.hpp"
#include "../mwbase/world.hpp"

#include "../mwworld/globals.hpp"
#include "../mwworld/class.hpp"
#include "../mwmechanics/creaturestats.hpp"
#include "../tes3mp/engine_coordinator.hpp"
#include "../tes3mp/player_profile_manager.hpp"

#include "backgroundimage.hpp"
#include "confirmationdialog.hpp"
#include "savegamedialog.hpp"
#include "multiplayerdialog.hpp"
#include "profiledialog.hpp"
#include "settingswindow.hpp"
#include "videowidget.hpp"

namespace MWGui
{
    void MenuVideo::run()
    {
        Misc::FrameRateLimiter frameRateLimiter
            = Misc::makeFrameRateLimiter(MWBase::Environment::get().getFrameRateLimit());
        const MWBase::WindowManager& windowManager = *MWBase::Environment::get().getWindowManager();
        bool paused = false;
        while (mRunning)
        {
            if (windowManager.isWindowVisible())
            {
                if (paused)
                {
                    mVideo->resume();
                    paused = false;
                }
                // If finished playing, start again
                if (!mVideo->update())
                    mVideo->playVideo("video\\menu_background.bik");
            }
            else if (!paused)
            {
                paused = true;
                mVideo->pause();
            }
            frameRateLimiter.limit();
        }
    }

    MenuVideo::MenuVideo(const VFS::Manager* vfs)
        : mRunning(true)
    {
        // Use black background to correct aspect ratio
        mVideoBackground = MyGUI::Gui::getInstance().createWidgetReal<MyGUI::ImageBox>(
            "ImageBox", 0, 0, 1, 1, MyGUI::Align::Default, "MainMenuBackground");
        mVideoBackground->setImageTexture("black");

        mVideo = mVideoBackground->createWidget<VideoWidget>(
            "ImageBox", 0, 0, 1, 1, MyGUI::Align::Stretch, "MainMenuBackground");
        mVideo->setVFS(vfs);

        mVideo->playVideo("video\\menu_background.bik");
        mThread = std::thread([this] { run(); });
    }

    void MenuVideo::resize(int screenWidth, int screenHeight)
    {
        const bool stretch = Settings::gui().mStretchMenuBackground;
        mVideoBackground->setSize(screenWidth, screenHeight);
        mVideo->autoResize(stretch);
        mVideo->setVisible(true);
    }

    MenuVideo::~MenuVideo()
    {
        mRunning = false;
        mThread.join();
        try
        {
            MyGUI::Gui::getInstance().destroyWidget(mVideoBackground);
        }
        catch (const MyGUI::Exception& e)
        {
            Log(Debug::Error) << "Error in the destructor: " << e.what();
        }
    }

    MainMenu::MainMenu(int w, int h, const VFS::Manager* vfs, const std::string& versionDescription,
        const std::filesystem::path& userDataPath, osg::Group* parent, Resource::ResourceSystem* resourceSystem)
        : WindowBase("openmw_mainmenu.layout")
        , mWidth(w)
        , mHeight(h)
        , mVFS(vfs)
        , mParent(parent)
        , mResourceSystem(resourceSystem)
        , mButtonBox(nullptr)
        , mBackground(nullptr)
    {
        getWidget(mVersionText, "VersionText");
        mVersionText->setCaption(versionDescription);

        if (!userDataPath.empty())
            mProfilePath = (userDataPath / "tes3mp" / "profiles.json").string();
        else
            mProfilePath = "profiles.json";

        mProfileManager = std::make_unique<TES3MP::OpenMWAdapter::PlayerProfileManager>();
        if (mProfileManager->load(mProfilePath))
            (void)mProfileManager->save(mProfilePath);

        constexpr VFS::Path::NormalizedView menuBackgroundVideo("video/menu_background.bik");

        mHasAnimatedMenu = mVFS->exists(menuBackgroundVideo);
        mDisableGamepadCursor = Settings::gui().mControllerMenus;

        updateMenu();
    }

    MainMenu::~MainMenu() = default;

    void MainMenu::onResChange(int w, int h)
    {
        mWidth = w;
        mHeight = h;

        updateMenu();
        if (mVideo)
            mVideo->resize(w, h);
    }

    void MainMenu::setVisible(bool visible)
    {
        if (visible)
            updateMenu();

        bool isMainMenu = MWBase::Environment::get().getWindowManager()->containsMode(MWGui::GM_MainMenu)
            && MWBase::Environment::get().getStateManager()->getState() == MWBase::StateManager::State_NoGame;

        showBackground(isMainMenu);

        if (visible)
        {
            if (isMainMenu)
            {
                if (mButtons["loadgame"]->getVisible())
                    MWBase::Environment::get().getWindowManager()->setKeyFocusWidget(mButtons["loadgame"]);
                else
                    MWBase::Environment::get().getWindowManager()->setKeyFocusWidget(mButtons["newgame"]);
            }
            else if (mRespawnButton && mRespawnButton->getVisible())
                MWBase::Environment::get().getWindowManager()->setKeyFocusWidget(mRespawnButton);
            else
                MWBase::Environment::get().getWindowManager()->setKeyFocusWidget(mButtons["return"]);
        }

        Layout::setVisible(visible);
    }

    void MainMenu::onNewGameConfirmed()
    {
        MWBase::Environment::get().getWindowManager()->removeGuiMode(MWGui::GM_MainMenu);
        MWBase::Environment::get().getStateManager()->newGame();
    }

    void MainMenu::onExitConfirmed()
    {
        MWBase::Environment::get().getStateManager()->requestQuit();
    }

    void MainMenu::onProfileChanged()
    {
        updateMenu();
    }

    void MainMenu::onButtonClicked(MyGUI::Widget* sender)
    {
        MWBase::WindowManager* winMgr = MWBase::Environment::get().getWindowManager();

        const std::string& name = *sender->getUserData<std::string>();
        winMgr->playSound(ESM::RefId::stringRefId("Menu Click"));
        if (name == "return")
            winMgr->removeGuiMode(GM_MainMenu);
        else if (name == "respawn")
        {
            auto* multiplayer = MWBase::Environment::get().getMultiplayerCoordinator();
            if (multiplayer && multiplayer->submitRespawn()) mRespawnButton->setEnabled(false);
        }
        else if (name == "credits")
            winMgr->playVideo("mw_credits.bik", true);
        else if (name == "exitgame")
        {
            if (MWBase::Environment::get().getStateManager()->getState() == MWBase::StateManager::State_NoGame)
                onExitConfirmed();
            else
            {
                ConfirmationDialog* dialog = winMgr->getConfirmationDialog();
                dialog->askForConfirmation("#{OMWEngine:QuitGameConfirmation}");
                dialog->eventOkClicked.clear();
                dialog->eventOkClicked += MyGUI::newDelegate(this, &MainMenu::onExitConfirmed);
                dialog->eventCancelClicked.clear();
            }
        }
        else if (name == "newgame")
        {
            if (MWBase::Environment::get().getStateManager()->getState() == MWBase::StateManager::State_NoGame)
                onNewGameConfirmed();
            else
            {
                ConfirmationDialog* dialog = winMgr->getConfirmationDialog();
                dialog->askForConfirmation("#{OMWEngine:NewGameConfirmation}");
                dialog->eventOkClicked.clear();
                dialog->eventOkClicked += MyGUI::newDelegate(this, &MainMenu::onNewGameConfirmed);
                dialog->eventCancelClicked.clear();
            }
        }
        else if (name == "multiplayer")
        {
            if (!mMultiplayerDialog)
                mMultiplayerDialog = std::make_unique<MultiplayerDialog>("127.0.0.1", mProfileManager.get());
            mMultiplayerDialog->updateProfileDisplay();
            mMultiplayerDialog->setVisible(true);
        }
        else if (name == "profile")
        {
            if (!mProfileDialog && mProfileManager)
            {
                mProfileDialog
                    = std::make_unique<ProfileDialog>(*mProfileManager, mProfilePath, mParent, mResourceSystem);
                mProfileDialog->eventProfileChanged += MyGUI::newDelegate(this, &MainMenu::onProfileChanged);
            }
            if (mProfileDialog)
                mProfileDialog->setVisible(true);
        }
        else if (name == "loadgame" || name == "savegame")
        {
            if (!mSaveGameDialog)
                mSaveGameDialog = std::make_unique<SaveGameDialog>();
            mSaveGameDialog->setLoadOrSave(name == "loadgame");
            mSaveGameDialog->setVisible(true);
        }

        if (winMgr->isSettingsWindowVisible() || name == "options")
        {
            winMgr->toggleSettingsWindow();
        }
    }

    bool MainMenu::onControllerButtonEvent(const SDL_ControllerButtonEvent& arg)
    {
        if (arg.button == SDL_CONTROLLER_BUTTON_A)
        {
            MWBase::Environment::get().getWindowManager()->injectKeyPress(MyGUI::KeyCode::Space, 0, false);
        }
        else if (arg.button == SDL_CONTROLLER_BUTTON_B || arg.button == SDL_CONTROLLER_BUTTON_START)
        {
            if (mButtons["return"]->getVisible())
                onButtonClicked(mButtons["return"]);
            else
                MWBase::Environment::get().getWindowManager()->injectKeyPress(MyGUI::KeyCode::Escape, 0, false);
        }
        else if (arg.button == SDL_CONTROLLER_BUTTON_DPAD_UP)
        {
            MyGUI::InputManager::getInstance().injectKeyPress(MyGUI::KeyCode::LeftShift);
            MWBase::Environment::get().getWindowManager()->injectKeyPress(MyGUI::KeyCode::Tab, 0, false);
            MyGUI::InputManager::getInstance().injectKeyRelease(MyGUI::KeyCode::LeftShift);
        }
        else if (arg.button == SDL_CONTROLLER_BUTTON_DPAD_DOWN)
        {
            MWBase::Environment::get().getWindowManager()->injectKeyPress(MyGUI::KeyCode::Tab, 0, false);
        }
        return true;
    }

    void MainMenu::showBackground(bool show)
    {
        if (mVideo && !show)
        {
            mVideo.reset();
        }
        if (mBackground && !show)
        {
            MyGUI::Gui::getInstance().destroyWidget(mBackground);
            mBackground = nullptr;
        }

        if (!show)
            return;

        const bool stretch = Settings::gui().mStretchMenuBackground;

        if (mHasAnimatedMenu)
        {
            if (!mVideo)
                mVideo.emplace(mVFS);

            const auto& viewSize = MyGUI::RenderManager::getInstance().getViewSize();
            int screenWidth = viewSize.width;
            int screenHeight = viewSize.height;
            mVideo->resize(screenWidth, screenHeight);
        }
        else
        {
            if (!mBackground)
            {
                mBackground = MyGUI::Gui::getInstance().createWidgetReal<BackgroundImage>(
                    "ImageBox", 0, 0, 1, 1, MyGUI::Align::Stretch, "MainMenuBackground");
                mBackground->setBackgroundImage("textures\\menu_morrowind.dds", true, stretch);
            }
            mBackground->setVisible(true);
        }
    }

    bool MainMenu::exit()
    {
        if (MWBase::Environment::get().getWindowManager()->isSettingsWindowVisible())
        {
            MWBase::Environment::get().getWindowManager()->toggleSettingsWindow();
            return false;
        }

        const auto* multiplayer = MWBase::Environment::get().getMultiplayerCoordinator();
        if (MWBase::Environment::get().getStateManager()->getState() == MWBase::StateManager::State_Running
            && multiplayer && multiplayer->ownsPlayerLives())
        {
            const auto player = MWBase::Environment::get().getWorld()->getPlayerPtr();
            if (player.getClass().getCreatureStats(player).isDead()) return false;
        }
        return MWBase::Environment::get().getStateManager()->getState() == MWBase::StateManager::State_Running;
    }

    void MainMenu::onFrame(float)
    {
        const auto* multiplayer = MWBase::Environment::get().getMultiplayerCoordinator();
        if (mRespawnButton
            && MWBase::Environment::get().getStateManager()->getState() == MWBase::StateManager::State_Running
            && multiplayer && multiplayer->ownsPlayerLives())
        {
            const auto player = MWBase::Environment::get().getWorld()->getPlayerPtr();
            if (mRespawnButton->getVisible() != player.getClass().getCreatureStats(player).isDead())
                updateMenu();
        }
        if (mRespawnButton && mRespawnButton->getVisible())
        {
            mRespawnButton->setEnabled(multiplayer && multiplayer->canRespawn());
        }
    }

    void MainMenu::updateMenu()
    {
        setCoord(0, 0, mWidth, mHeight);

        if (!mButtonBox)
            mButtonBox
                = mMainWidget->createWidget<MyGUI::Widget>({}, MyGUI::IntCoord(0, 0, 0, 0), MyGUI::Align::Default);

        int curH = 0;

        MWBase::StateManager::State state = MWBase::Environment::get().getStateManager()->getState();

        auto* multiplayer = MWBase::Environment::get().getMultiplayerCoordinator();
        const bool multiplayerDeath = state == MWBase::StateManager::State_Running && multiplayer
            && multiplayer->ownsPlayerLives() && [&] {
                const auto player = MWBase::Environment::get().getWorld()->getPlayerPtr();
                return player.getClass().getCreatureStats(player).isDead();
            }();
        if (!mDeathBackdrop)
        {
            mDeathBackdrop = mButtonBox->createWidget<MyGUI::Widget>(
                "BlackBG", MyGUI::IntCoord(0, 0, 180, 120), MyGUI::Align::Default);
            mDeathBackdrop->setNeedMouseFocus(false);
            mDeathBackdrop->setNeedKeyFocus(false);
        }
        mDeathBackdrop->setVisible(multiplayerDeath);
        if (!mDeathBorder)
        {
            mDeathBorder = mButtonBox->createWidget<MyGUI::Widget>(
                "MW_Box_Overlay", MyGUI::IntCoord(0, 0, 180, 120), MyGUI::Align::Default);
            mDeathBorder->setNeedMouseFocus(false);
            mDeathBorder->setNeedKeyFocus(false);
        }
        mDeathBorder->setVisible(multiplayerDeath);
        if (!mDeathText)
        {
            mDeathText = mButtonBox->createWidget<Gui::TextBox>(
                "SandBrightText", MyGUI::IntCoord(0, 0, 180, 28), MyGUI::Align::Default);
            mDeathText->setTextAlign(MyGUI::Align::Center);
            mDeathText->setCaptionWithReplacing("#{OMWEngine:MultiplayerDeath}");
        }
        mDeathText->setVisible(multiplayerDeath);
        if (!mRespawnButton)
        {
            mRespawnButton = mButtonBox->createWidget<Gui::Button>(
                "MW_Button", MyGUI::IntCoord(0, 0, 180, 28), MyGUI::Align::Default);
            mRespawnButton->setCaptionWithReplacing("#{OMWEngine:Respawn}");
            mRespawnButton->setUserData(std::string("respawn"));
            mRespawnButton->eventMouseButtonClick += MyGUI::newDelegate(this, &MainMenu::onButtonClicked);
        }
        mRespawnButton->setVisible(multiplayerDeath);
        mRespawnButton->setEnabled(multiplayerDeath && multiplayer->canRespawn());
        const bool showMultiplayer = state == MWBase::StateManager::State_NoGame && multiplayer
            && multiplayer->multiplayerState() != TES3MP::OpenMWAdapter::MultiplayerState::Connecting
            && multiplayer->multiplayerState() != TES3MP::OpenMWAdapter::MultiplayerState::Ready;

        const bool hasProfiles = mProfileManager && !mProfileManager->profiles().empty()
            && mProfileManager->activeProfile().has_value();

        if (!mMultiplayerBackdrop)
        {
            mMultiplayerBackdrop = mButtonBox->createWidget<MyGUI::Widget>(
                "BlackBG", MyGUI::IntCoord(0, 0, 180, 28), MyGUI::Align::Default);
            mMultiplayerBackdrop->setNeedMouseFocus(false);
            mMultiplayerBackdrop->setNeedKeyFocus(false);
        }
        mMultiplayerBackdrop->setVisible(showMultiplayer);
        if (!mMultiplayerButton)
        {
            mMultiplayerButton = mButtonBox->createWidget<Gui::Button>(
                "MW_Button", MyGUI::IntCoord(0, 0, 180, 28), MyGUI::Align::Default);
            mMultiplayerButton->setCaptionWithReplacing("Multiplayer");
            mMultiplayerButton->setUserData(std::string("multiplayer"));
            mMultiplayerButton->eventMouseButtonClick += MyGUI::newDelegate(this, &MainMenu::onButtonClicked);
        }
        mMultiplayerButton->setVisible(showMultiplayer);
        mMultiplayerButton->setEnabled(hasProfiles);

        if (!mProfileBackdrop)
        {
            mProfileBackdrop = mButtonBox->createWidget<MyGUI::Widget>(
                "BlackBG", MyGUI::IntCoord(0, 0, 180, 28), MyGUI::Align::Default);
            mProfileBackdrop->setNeedMouseFocus(false);
            mProfileBackdrop->setNeedKeyFocus(false);
        }
        mProfileBackdrop->setVisible(showMultiplayer);
        if (!mProfileButton)
        {
            mProfileButton = mButtonBox->createWidget<Gui::Button>(
                "MW_Button", MyGUI::IntCoord(0, 0, 180, 28), MyGUI::Align::Default);
            mProfileButton->setCaptionWithReplacing("Profiles");
            mProfileButton->setUserData(std::string("profile"));
            mProfileButton->eventMouseButtonClick += MyGUI::newDelegate(this, &MainMenu::onButtonClicked);
        }
        mProfileButton->setVisible(showMultiplayer);

        mVersionText->setVisible(state == MWBase::StateManager::State_NoGame);

        std::vector<std::string> buttons;

        if (state == MWBase::StateManager::State_Running && !multiplayerDeath)
            buttons.emplace_back("return");

        if (!multiplayerDeath) buttons.emplace_back("newgame");

        if (state == MWBase::StateManager::State_Running && !multiplayerDeath
            && MWBase::Environment::get().getWorld()->getGlobalInt(MWWorld::Globals::sCharGenState) == -1
            && MWBase::Environment::get().getWindowManager()->isSavingAllowed())
            buttons.emplace_back("savegame");

        if (!multiplayerDeath && MWBase::Environment::get().getStateManager()->characterBegin()
            != MWBase::Environment::get().getStateManager()->characterEnd())
            buttons.emplace_back("loadgame");

        buttons.emplace_back("options");

        if (state == MWBase::StateManager::State_NoGame)
            buttons.emplace_back("credits");

        buttons.emplace_back("exitgame");

        // Create new buttons if needed
        for (std::string_view id : { "return", "newgame", "savegame", "loadgame", "options", "credits", "exitgame" })
        {
            if (mButtons.find(id) == mButtons.end())
            {
                Gui::ImageButton* button = mButtonBox->createWidget<Gui::ImageButton>(
                    "ImageBox", MyGUI::IntCoord(0, curH, 0, 0), MyGUI::Align::Default);
                const std::string& buttonId = mButtons.emplace(id, button).first->first;
                button->setProperty("ImageHighlighted", "textures\\menu_" + buttonId + "_over.dds");
                button->setProperty("ImageNormal", "textures\\menu_" + buttonId + ".dds");
                button->setProperty("ImagePushed", "textures\\menu_" + buttonId + "_pressed.dds");
                button->eventMouseButtonClick += MyGUI::newDelegate(this, &MainMenu::onButtonClicked);
                button->setUserData(buttonId);
            }
        }

        const MyGUI::IntSize deathTextSize = mDeathText->getTextSize();
        const MyGUI::IntSize respawnTextSize = mRespawnButton->getTextSize();
        const MyGUI::IntSize mpTextSize = mMultiplayerButton->getTextSize();
        const MyGUI::IntSize profileTextSize = mProfileButton->getTextSize();
        const int deathTextW = std::max(180, deathTextSize.width + 24);
        const int deathTextH = std::max(24, deathTextSize.height + 8);
        const int respawnW = std::max(180, respawnTextSize.width + 36);
        const int respawnH = std::max(28, respawnTextSize.height + 12);
        const int mpBtnW = std::max({ 180, mpTextSize.width + 36, profileTextSize.width + 36 });
        const int mpBtnH = std::max({ 28, mpTextSize.height + 12, profileTextSize.height + 12 });

        // Start by hiding all buttons
        int maxwidth = multiplayerDeath ? std::max({ 220, deathTextW, respawnW }) : (showMultiplayer ? mpBtnW : 0);
        for (const auto& buttonPair : mButtons)
        {
            buttonPair.second->setVisible(false);
            MyGUI::IntSize requested = buttonPair.second->getRequestedSize();
            const int scaledWidth
                = requested.height > 0 ? static_cast<int>(requested.width / (requested.height / 64.f)) : requested.width;
            if (scaledWidth > maxwidth)
                maxwidth = scaledWidth;
        }

        const int padX = multiplayerDeath ? 24 : 0;
        const int padY = multiplayerDeath ? 18 : 0;
        const int boxWidth = maxwidth + padX * 2;
        if (multiplayerDeath)
        {
            curH = padY;
            mDeathText->setCoord(padX, curH, maxwidth, deathTextH);
            curH += deathTextH + 10;
            mRespawnButton->setCoord((boxWidth - respawnW) / 2, curH, respawnW, respawnH);
            curH += respawnH + 14;
        }

        // Now show and position the ones we want
        for (const std::string& buttonId : buttons)
        {
            auto it = mButtons.find(buttonId);
            assert(it != mButtons.end());
            Gui::ImageButton* button = it->second;
            button->setVisible(true);

            // By default, assume that all menu buttons textures should have 64 height.
            // If they have a different resolution, scale them.
            MyGUI::IntSize requested = button->getRequestedSize();
            float scale = requested.height / 64.f;

            button->setImageCoord(MyGUI::IntCoord(0, 0, requested.width, requested.height));
            // Trim off some of the excessive padding
            // TODO: perhaps do this within ImageButton?
            int height = requested.height;
            button->setImageTile(MyGUI::IntSize(requested.width, static_cast<int>(requested.height - 16 * scale)));
            button->setCoord(static_cast<int>((boxWidth - requested.width / scale) / 2), curH,
                static_cast<int>(requested.width / scale), static_cast<int>(height / scale - 16));
            curH += static_cast<int>(height / scale - 16);
        }

        if (multiplayerDeath)
        {
            curH += padY;
            mDeathBackdrop->setCoord(0, 0, boxWidth, curH);
            mDeathBorder->setCoord(0, 0, boxWidth, curH);
        }
        if (showMultiplayer)
        {
            curH += 8;
            const int mpLeft = (boxWidth - mpBtnW) / 2;
            mMultiplayerBackdrop->setCoord(mpLeft, curH, mpBtnW, mpBtnH);
            mMultiplayerButton->setCoord(mpLeft, curH, mpBtnW, mpBtnH);
            curH += mpBtnH + 8;
            mProfileBackdrop->setCoord(mpLeft, curH, mpBtnW, mpBtnH);
            mProfileButton->setCoord(mpLeft, curH, mpBtnW, mpBtnH);
            curH += mpBtnH + 8;
        }

        if (state == MWBase::StateManager::State_NoGame)
        {
            // Align with the background image
            int bottomPadding = 24;
            mButtonBox->setCoord(mWidth / 2 - boxWidth / 2, mHeight - curH - bottomPadding, boxWidth, curH);
        }
        else
            mButtonBox->setCoord(mWidth / 2 - boxWidth / 2, mHeight / 2 - curH / 2, boxWidth, curH);
    }
}
