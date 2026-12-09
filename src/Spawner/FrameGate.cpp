/**
*  yrpp-spawner
*
*  Copyright(C) 2023-present CnCNet
*
*  This program is free software: you can redistribute it and/or modify
*  it under the terms of the GNU General Public License as published by
*  the Free Software Foundation, either version 3 of the License, or
*  (at your option) any later version.
*
*  This program is distributed in the hope that it will be useful,
*  but WITHOUT ANY WARRANTY; without even the implied warranty of
*  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
*  GNU General Public License for more details.
*
*  You should have received a copy of the GNU General Public License
*  along with this program.If not, see <http://www.gnu.org/licenses/>.
*/

#include "FrameGate.h"

#include <Helpers/Macro.h>
#include <Fundamentals.h>
#include <Unsorted.h>
#include <SessionClass.h>
#include <GeneralDefinitions.h>
#include <IPXManagerClass.h>
#include <IPXConnClass.h>
#include <EventClass.h>
#include <Utilities/Debug.h>

#include <algorithm>
#include <climits>

bool FrameGate::Enabled = false;

namespace
{
	int  SafeThrough[FrameGate::MaxPeers];
	const IPXConnClass* PeerConnections[FrameGate::MaxPeers] = {};
	int PeerIDs[FrameGate::MaxPeers] = {};
	int peerCount = -1;
	bool topologyChanged = false;

	int  lastMaxAhead = -1;
	int  lastFSR = -1;
	long long guardUntilFrame = 0;

	int  lateDataLogged = 0;

	void ClearWatermarks()
	{
		for (int i = 0; i < FrameGate::MaxPeers; ++i)
			SafeThrough[i] = INT_MIN;
	}

	int ConnectionCount()
	{
		return IPXManagerClass::Instance.NumConnections;
	}

	bool CheckTopology()
	{
		if (topologyChanged)
			return false;

		const int nconn = ConnectionCount();
		if (nconn <= 0 || nconn > FrameGate::MaxPeers)
			return false;

		// Wait for the initial connections. Delete_Connection later compacts
		// this array; its indices are not stable player identities.
		if (peerCount < 0)
		{
			for (int i = 0; i < nconn; ++i)
			{
				const auto* connection = IPXManagerClass::Instance.Connection[i];
				if (!connection)
					return false;
				PeerConnections[i] = connection;
				PeerIDs[i] = connection->ID;
			}
			peerCount = nconn;
			return true;
		}

		topologyChanged = nconn != peerCount;
		for (int i = 0; i < nconn && !topologyChanged; ++i)
		{
			const auto* connection = IPXManagerClass::Instance.Connection[i];
			topologyChanged = connection != PeerConnections[i]
				|| (connection && connection->ID != PeerIDs[i]);
		}
		if (topologyChanged)
		{
			// Fail closed for the rest of this match. Never let a surviving
			// player inherit another player's safe-through watermark.
			ClearWatermarks();
			Debug::Log("[FrameGate] connections changed; using vanilla command-count gate until reset\n");
		}
		return !topologyChanged;
	}

	void CheckEpoch(int frame, int ma, int fsr)
	{
		bool shrink = (lastMaxAhead >= 0 && ma < lastMaxAhead)
			|| (lastFSR >= 0 && fsr < lastFSR);
		if (shrink)
		{
			ClearWatermarks();
			// A remote sender can be ahead of our current frame and still have
			// packets stamped with the previous, larger lead time.
			const auto oldLead = static_cast<long long>(std::max(lastMaxAhead, ma)) + std::max(lastFSR, fsr);
			guardUntilFrame = std::max(guardUntilFrame, frame + 2 * oldLead + 4);
			Debug::Log("[FrameGate] timing shrink at frame %d: MaxAhead %d->%d FSR %d->%d, guard until frame %lld\n",
				frame, lastMaxAhead, ma, lastFSR, fsr, guardUntilFrame);
		}
		lastMaxAhead = ma;
		lastFSR = fsr;
	}
}

void FrameGate::Reset()
{
	ClearWatermarks();
	lastMaxAhead = -1;
	peerCount = -1;
	topologyChanged = false;
	lastFSR = -1;
	guardUntilFrame = 0;
	lateDataLogged = 0;
}

// True if peer i either meets vanilla's raw command-count test, or its commands
// through the current frame are provably all in hand per SafeThrough[i].
int FrameGate::BlockingPeer(const TheirSync* peers, int count)
{
	const int frame = Unsorted::CurrentFrame;
	if (Enabled)
		CheckEpoch(frame, Game::Network::MaxAhead, Game::Network::FrameSendRate);
	const bool relax = Enabled && peers == Peers() && CheckTopology() && frame >= guardUntilFrame;
	for (int i = 0; i < count; ++i)
	{
		if (static_cast<unsigned int>(peers[i].CommandsReceived) >= static_cast<unsigned int>(peers[i].CommandsSent))
			continue;

		if (relax && SafeThrough[i] >= frame && peers[i].CommandsSent < USHRT_MAX
			&& peers[i].CommandsReceived < USHRT_MAX)
			continue;

		return i;
	}

	return -1;
}

// Updates SafeThrough[peer] from one received FRAMEINFO/FRAMESYNC packet's own
// Frame + cumulative CommandCount.
void FrameGate::OnReceive(unsigned int theirEntry, const EventClass& event)
{
	if (!Enabled || (event.Type != EventType::FrameInfo && event.Type != EventType::FrameSync))
		return;

	// Derive the array base from the YRpp binding rather than repeating its
	// address, so the two cannot drift apart.
	const auto theirBase = reinterpret_cast<unsigned>(Peers());
	if (theirEntry < theirBase)
		return;

	const unsigned offset = theirEntry - theirBase;
	if ((offset % sizeof(TheirSync)) != 0)
		return;

	const unsigned idx = offset / sizeof(TheirSync);
	if (idx >= MaxPeers || !CheckTopology() || idx >= static_cast<unsigned int>(peerCount))
		return;

	const int frame = Unsorted::CurrentFrame;
	CheckEpoch(frame, Game::Network::MaxAhead, Game::Network::FrameSendRate);
	if (frame < guardUntilFrame || event.Frame == 0 || event.Frame > INT_MAX)
		return;

	const int packetFrame = static_cast<int>(event.Frame);
	const int commandCount = event.FrameInfo.CommandCount;
	const int received = Peers()[idx].CommandsReceived;

	if (event.Type == EventType::FrameInfo && packetFrame < frame && lateDataLogged < 32)
	{
		Debug::Log("[FrameGate] late data: peer=%u stamp=%d current=%d cum=%d recv=%d safeThrough=%d\n",
			idx, packetFrame, frame, commandCount, received, SafeThrough[idx]);
		++lateDataLogged;
	}

	// The packet count is 16-bit. After it wraps, a small value can no longer
	// prove that the preceding commands arrived.
	if (received >= USHRT_MAX || Peers()[idx].CommandsSent >= USHRT_MAX)
		SafeThrough[idx] = INT_MIN;
	else if (commandCount <= received && packetFrame - 1 > SafeThrough[idx])
		SafeThrough[idx] = packetFrame - 1;
}

// Replaces vanilla's command-count loop in Wait_For_Players.
DEFINE_HOOK(0x6495D5, WaitForPlayers_FrameAwareGate, 0x7)
{
	enum { Satisfied = 0x6495F9, Gapped = 0x649610 };

	if (!FrameGate::Enabled || !SessionClass::IsMultiplayer())
		return 0;

	GET_STACK(const TheirSync*, peers, 0x748);
	const int count = ConnectionCount();
	if (peers != FrameGate::Peers() || count <= 0 || count > FrameGate::MaxPeers)
		return 0;

	const int gap = FrameGate::BlockingPeer(peers, count);
	if (gap < 0)
		return Satisfied;

	R->ESI(gap);
	return Gapped;
}

// Feeds every received data/framesync packet to FrameGate::OnReceive so
// SafeThrough stays current.
DEFINE_HOOK(0x64A3F9, ProcessReceivePacket_FrameGateRecord, 0x9)
{
	GET(unsigned int, theirEntry, EBP);
	GET(const EventClass*, event, EDI);
	GET_STACK(int, packetLength, 0xA0);
	constexpr int headerLength = offsetof(EventClass, FrameInfo) + sizeof(EventClass::FrameInfo);
	if (packetLength >= headerLength)
		FrameGate::OnReceive(theirEntry, *event);
	return 0;
}
