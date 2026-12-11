#ifndef MWGUI_JAILSCREEN_H
#define MWGUI_JAILSCREEN_H

#include <span>
#include <string>
#include <vector>

#include "timeadvancer.hpp"
#include "windowbase.hpp"

namespace MWGui
{
    class JailScreen : public WindowBase
    {
    public:
        JailScreen();
        void goToJail(int days);
        void goToJailServerAuthoritative(int days, std::span<const std::string> messages);

        void onFrame(float dt) override;

        bool exit() override { return false; }

        std::string_view getWindowIdForLua() const override { return "JailScreen"; }

    private:
        int mDays;
        bool mServerAuthoritative = false;
        std::vector<std::string> mServerMessages;

        float mFadeTimeRemaining;

        MyGUI::ScrollBar* mProgressBar;

        void onJailProgressChanged(int cur, int total);
        void onJailFinished();

        TimeAdvancer mTimeAdvancer;
    };
}

#endif
