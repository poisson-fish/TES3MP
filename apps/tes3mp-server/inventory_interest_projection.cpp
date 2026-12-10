#include "inventory_interest_projection.hpp"

#include <tes3mp/protocol_frame.hpp>

namespace TES3MP::ServerApp
{
    namespace
    {
        bool addFrame(std::vector<std::vector<std::byte>>& owned,
            std::vector<OutboundQueueSet::AtomicMessage>& messages, TransportConnectionId connection,
            TransportChannel channel, MessageClass messageClass, MessageKind kind, std::vector<std::byte> payload)
        {
            auto frame = encodeProtocolFrame(messageClass, kind, payload);
            if (!std::holds_alternative<std::vector<std::byte>>(frame))
                return false;
            owned.push_back(std::get<std::vector<std::byte>>(std::move(frame)));
            messages.push_back({ connection, channel, owned.back() });
            return true;
        }
    }

    bool appendInventoryInterestMessages(std::vector<std::vector<std::byte>>& owned,
        std::vector<OutboundQueueSet::AtomicMessage>& messages, TransportConnectionId connection,
        const InventoryInterestDelivery& delivery)
    try
    {
        if (!delivery.equipment)
            return false;
        const auto additional
            = delivery.playerInventory.size() + delivery.containers.size() + delivery.groundItems.size() + 1;
        owned.reserve(owned.size() + additional);
        messages.reserve(messages.size() + additional);
        for (const auto& baseline : delivery.playerInventory)
            if (!addFrame(owned, messages, connection, TransportChannel::ReliableOrdered,
                    MessageClass::ReliableOperation, MessageKind::ReliablePlayerInventoryBaseline,
                    encodeReliablePlayerInventoryBaseline(baseline)))
                return false;
        for (const auto& baseline : delivery.containers)
            if (!addFrame(owned, messages, connection, TransportChannel::ReliableOrdered,
                    MessageClass::ReliableOperation, MessageKind::ReliableContainerInventoryBaseline,
                    encodeReliableContainerInventoryBaseline(baseline)))
                return false;
        for (const auto& baseline : delivery.groundItems)
            if (!addFrame(owned, messages, connection, TransportChannel::ReliableOrdered,
                    MessageClass::ReliableOperation, MessageKind::ReliableGroundItemBaseline,
                    encodeReliableGroundItemBaseline(baseline)))
                return false;
        return addFrame(owned, messages, connection, TransportChannel::LatestWins, MessageClass::LatestWinsSnapshot,
            MessageKind::LatestWinsEquipmentSnapshot, encodeLatestWinsEquipmentSnapshot(*delivery.equipment));
    }
    catch (...)
    {
        return false;
    }
}
