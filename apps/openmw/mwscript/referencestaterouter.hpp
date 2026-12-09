#ifndef OPENMW_MWSCRIPT_REFERENCESTATEROUTER_H
#define OPENMW_MWSCRIPT_REFERENCESTATEROUTER_H

#include "referencestate.hpp"

#include <algorithm>
#include <vector>

namespace MWScript
{
    // Invocation-local dispatch over authority-owned, staged services. Resolving
    // a name does not authorize a write: its exact scoped Ptr must be bound too.
    // Services still validate target placement/life and own rollback/durability.
    // The originating context is never rewritten to impersonate the target.
    class ReferenceStateRouter final : public ReferenceState
    {
    public:
        static constexpr std::size_t MaximumTargets = 64;
        struct Binding
        {
            MWWorld::Ptr target;
            ReferenceState* state;
        };

        ReferenceStateRouter(const ExecutionContext& expected, ReferenceState& invocationState,
            std::span<const Binding> bindings)
            : mExpected(expected), mInvocationState(invocationState)
        {
            expected.validate();
            if (bindings.empty() || bindings.size() > MaximumTargets)
                throw std::invalid_argument("Script reference target bound exceeded");
            // Validate before allocating or installing any bindings.
            for (std::size_t i = 0; i < bindings.size(); ++i)
            {
                const auto& binding = bindings[i];
                if (binding.target.isEmpty() || !binding.target.hasLiveReference() || !binding.state
                    || std::ranges::any_of(bindings.first(i), [&](const auto& prior) {
                        return prior.target == binding.target;
                    }))
                    throw std::invalid_argument("Invalid or ambiguous script reference target");
            }
            mBindings.assign(bindings.begin(), bindings.end());
        }

        void enable(const ExecutionContext& c, const MWWorld::Ptr& p) override { target(c, p).enable(c, p); }
        void disable(const ExecutionContext& c, const MWWorld::Ptr& p) override { target(c, p).disable(c, p); }
        bool disabled(const ExecutionContext& c, const MWWorld::Ptr& p) const override
        { return target(c, p).disabled(c, p); }
        void aiTravel(const ExecutionContext& c, const MWWorld::Ptr& p, const std::array<float, 3>& destination,
            bool repeat, const ESM::RefId& actor, float duration) override
        { target(c, p).aiTravel(c, p, destination, repeat, actor, duration); }
        void aiPackage(const ExecutionContext& c, const MWWorld::Ptr& p, int type,
            const std::array<float, 3>& destination, bool repeat, const ESM::RefId& actor, float duration,
            std::string_view cell = {}, std::span<const unsigned char> idle = {}) override
        { target(c, p).aiPackage(c, p, type, destination, repeat, actor, duration, cell, idle); }
        bool aiPackageDone(const ExecutionContext& c, const MWWorld::Ptr& p) const override
        { return target(c, p).aiPackageDone(c, p); }
        int currentAiPackage(const ExecutionContext& c, const MWWorld::Ptr& p) const override
        { return target(c, p).currentAiPackage(c, p); }
        bool pcCell(const ExecutionContext& c, std::string_view name) const override
        { return invocation(c).pcCell(c, name); }
        float distance(const ExecutionContext& c, const MWWorld::Ptr& p, const ESM::RefId& to) const override
        { return target(c, p).distance(c, p, to); }
        void forceGreeting(const ExecutionContext& c, const MWWorld::Ptr& p) override
        { target(c, p).forceGreeting(c, p); }
        void goodbye(const ExecutionContext& c) override { invocation(c).goodbye(c); }
        bool onDeath(const ExecutionContext& c, const MWWorld::Ptr& p) override
        { return target(c, p).onDeath(c, p); }
        float health(const ExecutionContext& c, const MWWorld::Ptr& p, bool ratio) const override
        { return target(c, p).health(c, p, ratio); }
        const ESM::Position& position(const ExecutionContext& c, const MWWorld::Ptr& p) const override
        { return target(c, p).position(c, p); }
        void position(const ExecutionContext& c, const MWWorld::Ptr& p, const std::array<float, 3>& xyz,
            float yaw, const ESM::RefId& cell) override
        { target(c, p).position(c, p, xyz, yaw, cell); }
        bool cellChanged(const ExecutionContext& c) const override { return invocation(c).cellChanged(c); }
        bool menuMode(const ExecutionContext& c) const override { return invocation(c).menuMode(c); }
        bool playerSleeping(const ExecutionContext& c) const override { return invocation(c).playerSleeping(c); }
        bool onActivate(const ExecutionContext& c, const MWWorld::Ptr& p) override
        { return target(c, p).onActivate(c, p); }
        void activate(const ExecutionContext& c, const MWWorld::Ptr& p) override { target(c, p).activate(c, p); }
        int itemCount(const ExecutionContext& c, const MWWorld::Ptr& p, const ESM::RefId& item) const override
        { return target(c, p).itemCount(c, p, item); }
        void addItem(const ExecutionContext& c, const MWWorld::Ptr& p, const ESM::RefId& item, int count) override
        { target(c, p).addItem(c, p, item, count); }
        void removeItem(const ExecutionContext& c, const MWWorld::Ptr& p, const ESM::RefId& item, int count) override
        { target(c, p).removeItem(c, p, item, count); }
        bool hasSpell(const ExecutionContext& c, const MWWorld::Ptr& p, const ESM::RefId& spell) const override
        { return target(c, p).hasSpell(c, p, spell); }
        void addSpell(const ExecutionContext& c, const MWWorld::Ptr& p, const ESM::RefId& spell) override
        { target(c, p).addSpell(c, p, spell); }
        void removeSpell(const ExecutionContext& c, const MWWorld::Ptr& p, const ESM::RefId& spell) override
        { target(c, p).removeSpell(c, p, spell); }
        void startCombat(const ExecutionContext& c, const MWWorld::Ptr& p, const ESM::RefId& actor) override
        { target(c, p).startCombat(c, p, actor); }
        void stopCombat(const ExecutionContext& c, const MWWorld::Ptr& p) override { target(c, p).stopCombat(c, p); }
        void setAiSetting(const ExecutionContext& c, const MWWorld::Ptr& p, int setting, int value) override
        { target(c, p).setAiSetting(c, p, setting, value); }
        void cast(const ExecutionContext& c, const MWWorld::Ptr& p, const ESM::RefId& spell,
            const ESM::RefId& actor) override
        { target(c, p).cast(c, p, spell, actor); }
        void setForceSneak(const ExecutionContext& c, const MWWorld::Ptr& p, bool sneak) override
        { target(c, p).setForceSneak(c, p, sneak); }
        bool forceSneak(const ExecutionContext& c, const MWWorld::Ptr& p) const override
        { return target(c, p).forceSneak(c, p); }
        int deathCount(const ExecutionContext& c, const ESM::RefId& id) const override
        { return invocation(c).deathCount(c, id); }

    private:
        ReferenceState& invocation(const ExecutionContext& context) const
        {
            if (context != mExpected)
                throw std::invalid_argument("Script reference invocation mismatch");
            return mInvocationState;
        }
        ReferenceState& target(const ExecutionContext& context, const MWWorld::Ptr& ptr) const
        {
            invocation(context);
            if (ptr.isEmpty() || !ptr.hasLiveReference())
                throw std::invalid_argument("Script reference target unavailable");
            const auto found = std::ranges::find(mBindings, ptr, &Binding::target);
            if (found == mBindings.end() || !found->target.hasLiveReference())
                throw std::invalid_argument("Script reference target not admitted");
            return *found->state;
        }
        ExecutionContext mExpected;
        ReferenceState& mInvocationState;
        std::vector<Binding> mBindings;
    };
}
#endif
