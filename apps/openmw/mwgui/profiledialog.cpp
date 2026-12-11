#include "profiledialog.hpp"

#include <MyGUI_Button.h>
#include <MyGUI_ComboBox.h>
#include <MyGUI_EditBox.h>
#include <MyGUI_TextBox.h>

#include <components/esm3/loadnpc.hpp>
#include <components/esm3/loadrace.hpp>

#include "../mwbase/environment.hpp"
#include "../mwbase/windowmanager.hpp"
#include "../mwworld/esmstore.hpp"
#include "../tes3mp/player_profile_manager.hpp"

#include "race.hpp"

namespace MWGui
{
    namespace
    {
        std::string formatAppearanceSummary(const std::optional<TES3MP::OpenMWAdapter::PlayerProfileAppearance>& appearance)
        {
            if (!appearance)
                return "Appearance: Not set (chosen on server)";
            std::string raceName = appearance->race;
            const auto store = MWBase::Environment::get().getESMStore();
            if (const auto* race = store->get<ESM::Race>().search(ESM::RefId::stringRefId(appearance->race));
                race && !race->mName.empty())
                raceName = race->mName;
            return "Appearance: " + raceName + (appearance->male ? " (Male)" : " (Female)");
        }
    }

    ProfileDialog::ProfileDialog(TES3MP::OpenMWAdapter::PlayerProfileManager& manager, std::string profilePath,
        osg::Group* parent, Resource::ResourceSystem* resourceSystem)
        : WindowModal("openmw_profile_dialog.layout")
        , mManager(manager)
        , mProfilePath(std::move(profilePath))
        , mParent(parent)
        , mResourceSystem(resourceSystem)
    {
        getWidget(mProfileSelect, "ProfileSelect");
        getWidget(mUsername, "Username");
        getWidget(mPassword, "Password");
        getWidget(mAppearanceLabel, "AppearanceLabel");
        getWidget(mAppearance, "Appearance");
        getWidget(mStatusMessage, "StatusMessage");
        getWidget(mAdd, "Add");
        getWidget(mDelete, "Delete");
        getWidget(mClose, "Close");

        mPassword->setEditPassword(true);

        mProfileSelect->eventComboChangePosition += MyGUI::newDelegate(this, &ProfileDialog::onProfileSelected);
        mAppearance->eventMouseButtonClick += MyGUI::newDelegate(this, &ProfileDialog::onEditAppearance);
        mAdd->eventMouseButtonClick += MyGUI::newDelegate(this, &ProfileDialog::onAdd);
        mDelete->eventMouseButtonClick += MyGUI::newDelegate(this, &ProfileDialog::onDelete);
        mClose->eventMouseButtonClick += MyGUI::newDelegate(this, &ProfileDialog::onClose);

        mControllerButtons.mA = "#{Interface:OK}";
        mControllerButtons.mB = "#{Interface:Cancel}";

        refreshProfiles();
        center();
    }

    ProfileDialog::~ProfileDialog() = default;

    MyGUI::Widget* ProfileDialog::getDefaultKeyFocus()
    {
        return mUsername;
    }

    bool ProfileDialog::exit()
    {
        if (mRaceDialog)
        {
            onAppearanceCancel();
            return false;
        }
        setVisible(false);
        return true;
    }

    void ProfileDialog::updateAppearanceSummary()
    {
        const auto active = mManager.activeProfile();
        if (mAppearanceLabel)
        {
            if (active)
                mAppearanceLabel->setCaption(formatAppearanceSummary(active->appearance));
            else
                mAppearanceLabel->setCaption("Appearance: (No profile selected)");
        }
        if (mAppearance)
            mAppearance->setEnabled(active.has_value() && mParent != nullptr && mResourceSystem != nullptr);
    }

    void ProfileDialog::refreshProfiles()
    {
        mProfileSelect->removeAllItems();
        const auto& profiles = mManager.profiles();
        std::size_t activeIndex = MyGUI::ITEM_NONE;

        for (std::size_t index = 0; index < profiles.size(); ++index)
        {
            mProfileSelect->addItem(profiles[index].username);
            if (profiles[index].username == mManager.activeUsername())
                activeIndex = index;
        }

        if (activeIndex != MyGUI::ITEM_NONE)
        {
            mProfileSelect->setIndexSelected(activeIndex);
            const auto& active = profiles[activeIndex];
            mUsername->setCaption(active.username);
            mPassword->setCaption("");
            mDelete->setEnabled(true);
        }
        else if (!profiles.empty())
        {
            mProfileSelect->setIndexSelected(0);
            mManager.setActive(profiles[0].username);
            mUsername->setCaption(profiles[0].username);
            mPassword->setCaption("");
            mDelete->setEnabled(true);
        }
        else
        {
            mUsername->setCaption("");
            mPassword->setCaption("");
            mDelete->setEnabled(false);
        }
        updateAppearanceSummary();
    }

    void ProfileDialog::onProfileSelected(MyGUI::ComboBox* sender, std::size_t index)
    {
        if (index == MyGUI::ITEM_NONE)
            return;

        const auto username = sender->getItemNameAt(index);
        const auto previous = mManager;
        mManager.setActive(username);
        if (const auto profile = mManager.activeProfile())
        {
            mUsername->setCaption(profile->username);
            mPassword->setCaption("");
            mStatusMessage->setCaption("Selected profile: " + profile->username);
            mDelete->setEnabled(true);
            updateAppearanceSummary();
            if (!mManager.save(mProfilePath))
            {
                mManager = previous;
                refreshProfiles();
                mStatusMessage->setCaption("Error: Profile selection could not be saved");
                return;
            }
            eventProfileChanged();
        }
    }

    void ProfileDialog::onEditAppearance(MyGUI::Widget*)
    {
        const auto active = mManager.activeProfile();
        if (!active || !mParent || !mResourceSystem)
            return;

        auto winMgr = MWBase::Environment::get().getWindowManager();
        winMgr->removeDialog(std::move(mRaceDialog));
        mRaceDialog = std::make_unique<RaceDialog>(mParent, mResourceSystem);
        mRaceDialog->setNextButtonShow(false);
        mRaceDialog->setStandaloneCancel(true);
        if (active->appearance)
        {
            mRaceDialog->setInitialAppearance(ESM::RefId::stringRefId(active->appearance->race),
                active->appearance->male, ESM::RefId::stringRefId(active->appearance->head),
                ESM::RefId::stringRefId(active->appearance->hair));
        }
        mRaceDialog->eventDone += MyGUI::newDelegate(this, &ProfileDialog::onAppearanceDone);
        mRaceDialog->eventBack += MyGUI::newDelegate(this, &ProfileDialog::onAppearanceCancel);
        setVisible(false);
        mRaceDialog->setVisible(true);
    }

    void ProfileDialog::onAppearanceDone(WindowBase*)
    {
        if (!mRaceDialog)
            return;

        const ESM::NPC& result = mRaceDialog->getResult();
        const TES3MP::OpenMWAdapter::PlayerProfileAppearance appearance{
            std::string(result.mRace.getRefIdString()),
            std::string(result.mHead.getRefIdString()),
            std::string(result.mHair.getRefIdString()),
            result.isMale(),
        };

        auto winMgr = MWBase::Environment::get().getWindowManager();
        winMgr->removeDialog(std::move(mRaceDialog));
        setVisible(true);

        const auto active = mManager.activeProfile();
        if (!active)
            return;

        if (!TES3MP::OpenMWAdapter::PlayerProfileManager::isValidAppearance(appearance))
        {
            mStatusMessage->setCaption("Error: Selected appearance is invalid");
            return;
        }

        const auto previous = mManager;
        if (!mManager.setAppearance(active->username, appearance) || !mManager.save(mProfilePath))
        {
            mManager = previous;
            refreshProfiles();
            mStatusMessage->setCaption("Error: Appearance could not be saved");
            return;
        }

        updateAppearanceSummary();
        mStatusMessage->setCaption("Appearance saved for " + active->username);
        eventProfileChanged();
    }

    void ProfileDialog::onAppearanceCancel()
    {
        auto winMgr = MWBase::Environment::get().getWindowManager();
        winMgr->removeDialog(std::move(mRaceDialog));
        setVisible(true);
    }

    void ProfileDialog::onAdd(MyGUI::Widget*)
    {
        const std::string username = mUsername->getCaption();
        const std::string password = mPassword->getCaption();

        if (!TES3MP::OpenMWAdapter::PlayerProfileManager::isValidUsername(username))
        {
            mStatusMessage->setCaption("Error: Username must be 3-32 chars (letters, digits, _)");
            return;
        }

        if (!TES3MP::OpenMWAdapter::PlayerProfileManager::isValidPassword(password))
        {
            mStatusMessage->setCaption("Error: Password must be 1-256 bytes");
            return;
        }

        const auto previous = mManager;
        if (!mManager.addProfile(username, password))
        {
            mStatusMessage->setCaption("Error: Profile already exists with that username");
            return;
        }

        if (!mManager.save(mProfilePath))
        {
            mManager = previous;
            mStatusMessage->setCaption("Error: Profile could not be saved");
            return;
        }
        refreshProfiles();
        mStatusMessage->setCaption("Profile created: " + username + " (click Appearance to customize)");
        eventProfileChanged();
    }

    void ProfileDialog::onDelete(MyGUI::Widget*)
    {
        const std::string username = mUsername->getCaption();
        if (username.empty())
            return;

        const auto previous = mManager;
        if (mManager.deleteProfile(username))
        {
            if (!mManager.save(mProfilePath))
            {
                mManager = previous;
                mStatusMessage->setCaption("Error: Profile deletion could not be saved");
                return;
            }
            refreshProfiles();
            mStatusMessage->setCaption("Profile deleted: " + username);
            eventProfileChanged();
        }
    }

    void ProfileDialog::onClose(MyGUI::Widget*)
    {
        exit();
    }
}
