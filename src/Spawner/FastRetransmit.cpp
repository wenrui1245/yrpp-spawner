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

#include "FastRetransmit.h"
#include "PacketRedundancy.h"

#include <Helpers/Macro.h>
#include <SessionClass.h>
#include <GeneralDefinitions.h>
#include <IPXManagerClass.h>
#include <ConnectionClass.h>
#include <IPXConnClass.h>
#include <Utilities/Debug.h>

#include <algorithm>
#include <climits>

bool FastRetransmit::Enabled = false;
bool FastRetransmit::Backoff = true;

namespace
{
	struct PeerEstimator
	{
		const ConnectionClass* connection;
		int connectionID;
		bool initialized;
		int srtt;
		int rttvar;
		int rto;
		int cleanSamples;
	};

	PeerEstimator Peers[FastRetransmit::MaxPeers] = {};
	int LastLoggedRetryDelta = -1;

	int ClampTicks(int value)
	{
		if (value < FastRetransmit::MinTicks)
			return FastRetransmit::MinTicks;
		if (value > FastRetransmit::MaxTicks)
			return FastRetransmit::MaxTicks;
		return value;
	}

	int ActiveConnectionCount()
	{
		const GameMode gm = SessionClass::Instance.GameMode;
		if (gm != GameMode::LAN && gm != GameMode::Internet)
			return 0;

		int nconn = static_cast<int>(IPXManagerClass::Instance.NumConnections);
		const int arraySize = sizeof(IPXManagerClass::Instance.Connection) / sizeof(IPXManagerClass::Instance.Connection[0]);
		if (nconn < 0) nconn = 0;
		if (nconn > arraySize) nconn = arraySize;
		return nconn;
	}

	// Only live private connections participate in the shared retry timer.
	// Discard departed peers so their frozen RTO cannot dominate the maximum.
	const IPXConnClass* FindLiveConnection(const ConnectionClass* connection)
	{
		if (!connection)
			return nullptr;

		const int nconn = ActiveConnectionCount();
		for (int i = 0; i < nconn; ++i)
		{
			const auto* active = IPXManagerClass::Instance.Connection[i];
			if (active == connection)
				return active;
		}
		return nullptr;
	}

	void PruneDeadSlots()
	{
		for (auto& peer : Peers)
		{
			const auto* active = FindLiveConnection(peer.connection);
			if (!active || active->ID != peer.connectionID)
				peer = {};
		}
	}

	PeerEstimator* FindSlot(const IPXConnClass* connection)
	{
		PeerEstimator* freeSlot = nullptr;
		for (int i = 0; i < FastRetransmit::MaxPeers; ++i)
		{
			if (Peers[i].connection == connection)
				return &Peers[i];
			if (!Peers[i].connection && !freeSlot)
				freeSlot = &Peers[i];
		}

		if (!freeSlot)
			return nullptr;

		*freeSlot = PeerEstimator{};
		freeSlot->connection = connection;
		freeSlot->connectionID = connection->ID;
		return freeSlot;
	}
}

void FastRetransmit::Reset()
{
	LastLoggedRetryDelta = -1;
	for (int i = 0; i < MaxPeers; ++i)
		Peers[i] = PeerEstimator{};
}

// Feeds one clean (non-retransmitted) RTT sample into that peer's smoothed estimate.
void FastRetransmit::SampleRTT(const ConnectionClass* connection, unsigned int delay, int sendCount)
{
	if (!Enabled)
		return;

	// Karn: ignore RTT measurements for retransmitted packets.
	if (sendCount != 1)
		return;
	if (delay > MaxTicks)
		return;
	const auto* active = FindLiveConnection(connection);
	if (!active)
		return;

	const int delayTicks = static_cast<int>(delay);
	PruneDeadSlots();
	PeerEstimator* peer = FindSlot(active);
	if (!peer)
		return;

	if (!peer->initialized)
	{
		peer->initialized = true;
		peer->srtt = delayTicks;
		peer->rttvar = delayTicks > 1 ? delayTicks / 2 : 1;
	}
	else
	{
		int err = peer->srtt - delayTicks;
		if (err < 0) err = -err;
		peer->rttvar = (peer->rttvar * 3 + err) / 4;
		if (peer->rttvar < 1) peer->rttvar = 1;
		peer->srtt = (peer->srtt * 7 + delayTicks) / 8;
	}

	int margin = peer->rttvar * 4;
	if (margin < MarginTicks)
		margin = MarginTicks;
	peer->rto = ClampTicks(peer->srtt + margin);
	++peer->cleanSamples;
}

int FastRetransmit::ActivePeers()
{
	return ActiveConnectionCount();
}

int FastRetransmit::InitializedPeers()
{
	int count = 0;
	for (int i = 0; i < MaxPeers; ++i)
		if (Peers[i].connection && Peers[i].initialized)
			++count;
	return count;
}

// The timer applies to every live peer, so keep vanilla timing until all of
// them have a clean sample. A fast peer must not set an unsampled peer's RTO.
int FastRetransmit::EffectiveRTO()
{
	const int nconn = ActiveConnectionCount();
	if (nconn <= 0)
		return 0;

	PruneDeadSlots();
	if (InitializedPeers() != nconn)
		return 0;

	int rto = 0;
	bool any = false;
	for (int i = 0; i < MaxPeers; ++i)
	{
		if (Peers[i].connection && Peers[i].initialized)
		{
			any = true;
			if (Peers[i].rto > rto)
				rto = Peers[i].rto;
		}
	}
	return any ? ClampTicks(rto) : 0;
}

int FastRetransmit::CleanSamples()
{
	int total = 0;
	for (int i = 0; i < MaxPeers; ++i)
		total += Peers[i].cleanSamples;
	return total;
}

// ConnectionClass::Service_Send_Queue, at the point an ACK'd PACKET_DATA_ACK
// entry's round-trip is about to be folded into the queue's response time.
DEFINE_HOOK(0x48C436, ConnectionClass_ServiceSendQueue_RTTSample, 0x8)
{
	if (FastRetransmit::Enabled)
	{
		GET(const ConnectionClass*, conn, EDI);
		GET(const SendQueueType*, entry, EBX);
		GET(unsigned int, now, EBP);

		FastRetransmit::SampleRTT(conn, now - static_cast<unsigned int>(entry->FirstTime), entry->SendCount);
	}
	return 0;
}

// IPXManagerClass::Set_Timing entry. We overwrite retrydelta in place from the
// maximum clean per-peer RTO. Only shortens, never lengthens.
DEFINE_HOOK(0x540C60, IPXManagerClass_SetTiming_FastRetransmit, 0x8)
{
	if (!FastRetransmit::Enabled)
		return 0;

	GET_STACK(bool, setGlobalTiming, 0x10);
	if (setGlobalTiming)
		return 0;

	int retryDelta = FastRetransmit::EffectiveRTO();
	if (retryDelta <= 0)
		return 0;

	GET_STACK(int, original, 0x4);
	if (retryDelta < original)
	{
		R->Stack<int>(0x4, retryDelta);

		if (retryDelta != LastLoggedRetryDelta)
		{
			LastLoggedRetryDelta = retryDelta;
			Debug::Log("[FastRetransmit] RetryDelta %d -> %d ticks (peers=%d/%d clean=%d)\n",
				original, retryDelta,
				FastRetransmit::InitializedPeers(), FastRetransmit::ActivePeers(), FastRetransmit::CleanSamples());
		}
	}

	return 0;
}

DEFINE_HOOK(0x48C4AE, ConnectionClass_ServiceSendQueue_Backoff, 0x5)
{
	enum { Compare = 0x48C4B3 };

	GET(const ConnectionClass*, conn, EDI);
	GET(const SendQueueType*, entry, ESI);
	GET(unsigned int, now, EBP);
	GET(unsigned int, lastTime, ECX);

	const unsigned int retryDelta = conn->RetryDelta;
	const int sendCount = entry->SendCount;
	const unsigned int elapsed = now - lastTime;

	if (!FastRetransmit::Enabled || !FastRetransmit::Backoff || sendCount <= 1
		|| retryDelta > INT_MAX || !FindLiveConnection(conn))
	{
		if (sendCount > 0 && elapsed > retryDelta)
			PacketRedundancy::NoteResend(conn);
		return 0;
	}

	const int prior = std::min(sendCount - 1, FastRetransmit::BackoffCap);
	const auto base = std::max(retryDelta, static_cast<unsigned int>(FastRetransmit::MinTicks));
	const auto backedOff = base + static_cast<unsigned long long>(base) * prior / 2;
	const auto effective = static_cast<unsigned int>(std::min(backedOff, static_cast<unsigned long long>(INT_MAX)));
	if (elapsed > effective)
		PacketRedundancy::NoteResend(conn);

	R->EAX(effective);
	R->EDX(now);
	return Compare;
}
