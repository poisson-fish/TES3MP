#ifndef OPENMW_MWGUI_PROFILEDIALOG_HPP
#define OPENMW_MWGUI_PROFILEDIALOG_HPP

#include "windowbase.hpp"

#include <memory>
#include <string>

namespace MyGUI
{
    class Button;
    class ComboBox;
    class EditBox;
    class TextBox;
}

namespace osg
{
    class Group;
}

namespace Resource
{
    class ResourceSystem;
}

namespace TES3MP::OpenMWAdapter
{
    class PlayerProfileManager;
}

namespace MWGui
{
    class RaceDialog;

    class ProfileDialog final : public WindowModal
    {
    public:
        explicit ProfileDialog(TES3MP::OpenMWAdapter::PlayerProfileManager& manager, std::string profilePath,
            osg::Group* parent = nullptr, Resource::ResourceSystem* resourceSystem = nullptr);
        ~ProfileDialog() override;
        bool exit() override;
        MyGUI::Widget* getDefaultKeyFocus() override;

        typedef MyGUI::delegates::MultiDelegate<> EventHandle_ProfileChanged;
        EventHandle_ProfileChanged eventProfileChanged;

    private:
        void refreshProfiles();
        void updateAppearanceSummary();
        void onProfileSelected(MyGUI::ComboBox* sender, std::size_t index);
        void onEditAppearance(MyGUI::Widget* sender);
        void onAppearanceDone(WindowBase* sender);
        void onAppearanceCancel();
        void onAdd(MyGUI::Widget* sender);
        void onDelete(MyGUI::Widget* sender);
        void onClose(MyGUI::Widget* sender);

        TES3MP::OpenMWAdapter::PlayerProfileManager& mManager;
        std::string mProfilePath;
        osg::Group* mParent = nullptr;
        Resource::ResourceSystem* mResourceSystem = nullptr;

        MyGUI::ComboBox* mProfileSelect = nullptr;
        MyGUI::EditBox* mUsername = nullptr;
        MyGUI::EditBox* mPassword = nullptr;
        MyGUI::TextBox* mAppearanceLabel = nullptr;
        MyGUI::Button* mAppearance = nullptr;
        MyGUI::TextBox* mStatusMessage = nullptr;
        MyGUI::Button* mAdd = nullptr;
        MyGUI::Button* mDelete = nullptr;
        MyGUI::Button* mClose = nullptr;

        std::unique_ptr<RaceDialog> mRaceDialog;
    };
}

#endif
