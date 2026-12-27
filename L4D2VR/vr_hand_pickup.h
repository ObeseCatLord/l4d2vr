#pragma once

// The empty hand's contact pickup on the server side (2.0.16, review 2.0.15
// A1, C3). The game's own FindUseEntity cannot be asked "what is at the hand":
// it measures its radius from the player's body axis at eye height, and a dot
// limit <= 0 means its default cone, so a 24 cm radius never reached an item at
// arm's length. The host therefore looks for the item itself: the nearest
// pickup to the decoded hand whose bounds are within the grab reach, that the
// game lets this player use and that is not behind a wall. The game's normal
// PlayerUse then runs on it. std-only, unit tested.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <initializer_list>

namespace l4d2vr_hand_pickup
{
    // Source units per real metre, for every player: the host's own VRScale is
    // not the guest's (C3).
    constexpr float kUnitsPerMeter = 43.2f;
    // A little more than the client's own contact test (0.18 m), so a network
    // step between the squeeze and the decode does not refuse what was touched.
    constexpr float kReachMeters = 0.24f;
    constexpr float kReachUnits = kReachMeters * kUnitsPerMeter;
    // Items larger than this are no items (bounds not set up yet).
    constexpr float kMaxItemDiagonal = 128.0f;

    // The same items the client offers (GripPickupCandidateTouchesHand): loose
    // weapons and equipment and their map spawners. Never doors, survivors,
    // mounted guns or carried props. The off hand takes a pistol only.
    // spawnerIsPistol: a generic "weapon_spawn" that holds a pistol.
    inline bool ClassTakesPart(const char* serverClass, bool offHand, bool spawnerIsPistol)
    {
        if (!serverClass || std::strncmp(serverClass, "weapon_", 7) != 0)
            return false;
        const char* const name = serverClass + 7;
        if (offHand)
            return std::strcmp(name, "pistol") == 0 || std::strcmp(name, "pistol_spawn") == 0 ||
                (std::strcmp(name, "spawn") == 0 && spawnerIsPistol);
        for (const char* carried : { "gascan", "propanetank", "oxygentank", "fireworkcrate", "cola_bottles", "gnome" })
            if (std::strncmp(name, carried, std::strlen(carried)) == 0)
                return false;
        return true;
    }

    // The nearest candidate wins; candidates out of reach are never kept. The
    // caller asks the costly questions (may the game use it, is it in sight)
    // nearest first.
    template <class Entity, std::size_t N = 16>
    class Nearest
    {
    public:
        struct Entry { Entity entity{}; float distance = 0.0f; };

        void Offer(Entity entity, float distance, float reach = kReachUnits)
        {
            if (!std::isfinite(distance) || distance < 0.0f)
                return;
            if (!m_HasClosest || distance < m_Closest)
            {
                m_HasClosest = true;
                m_Closest = distance;
            }
            if (distance > reach)
                return;
            std::size_t at = m_Count;
            while (at > 0 && m_Entries[at - 1].distance > distance)
                --at;
            if (at >= N)
                return;
            const std::size_t last = (std::min)(m_Count, N - 1);
            for (std::size_t i = last; i > at; --i)
                m_Entries[i] = m_Entries[i - 1];
            m_Entries[at] = Entry{ entity, distance };
            if (m_Count < N)
                ++m_Count;
        }
        std::size_t Count() const { return m_Count; }
        const Entry& operator[](std::size_t i) const { return m_Entries[i]; }
        // The nearest item offered at all, for the log when nothing was in reach.
        bool HasClosest() const { return m_HasClosest; }
        float ClosestDistance() const { return m_Closest; }

    private:
        Entry m_Entries[N]{};
        std::size_t m_Count = 0;
        bool m_HasClosest = false;
        float m_Closest = 0.0f;
    };

    // In sight: from the eyes, or by a hand that is itself in sight (reaching
    // around a corner or behind a crate). A hand poked through a wall takes
    // nothing.
    inline bool InSight(bool eyeSeesItem, bool eyeSeesHand, bool handSeesItem)
    {
        return eyeSeesItem || (eyeSeesHand && handSeesItem);
    }

    // A sight line that stops within a few units of its end has arrived: the
    // table an item lies on touches the item's own bounds.
    inline bool SightLineClear(bool startSolid, float fraction, float length, float slack = 4.0f)
    {
        if (startSolid || !std::isfinite(fraction) || !std::isfinite(length))
            return false;
        return fraction >= 1.0f || (1.0f - fraction) * length <= slack;
    }
}
