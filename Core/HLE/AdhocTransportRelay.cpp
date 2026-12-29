// Copyright (c) 2012- PPSSPP Project.

// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License 2.0 for more details.

// A copy of the GPL 2.0 should have been included with the program.
// If not, see http://www.gnu.org/licenses/

// Official git repository and contact information can be found at
// https://github.com/hrydgard/ppsspp and http://www.ppsspp.org/.

// The relay transport: ad hoc sockets carried by an aemu_postoffice server.

#include "ppsspp_config.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "Common/Net/SocketCompat.h"
#include "Common/Data/Text/I18n.h"
#include "Common/System/OSD.h"
#include "Common/StringUtils.h"
#include "Common/TimeUtil.h"

#include "Core/Config.h"
#include "Core/CoreTiming.h"
#include "Core/Instance.h"
#include "Core/Util/PortManager.h"
#include "Core/HLE/HLE.h"
#include "Core/HLE/ErrorCodes.h"
#include "Core/HLE/sceKernelThread.h"
#include "Core/HLE/sceNetAdhoc.h"
#include "Core/HLE/AdhocTransport.h"
#include "Core/HLE/NetAdhocCommon.h"
#include "Core/HLE/NetInetConstants.h"

#include "ext/aemu_postoffice/client/postoffice_client.h"

#ifdef _WIN32
#undef errno
#define errno WSAGetLastError()
#endif

static void closeRelayBacklog(const AdhocSocket *listener);
static void closeRelayPtpQueue(const AdhocSocket *sock);

// A PTP connect runs on its own thread and can stay inside the postoffice library while the relay
// waits for the listener to accept it. Closing the socket must not wait for that thread: the state
// outlives the socket, and an abandoned connect closes whatever handle it gets instead of storing it.
struct RelayConnectState {
	std::mutex mutex;
	std::atomic<bool> cancel{false};
	void *handle = nullptr;
	int result = 0;
	bool done = false;
	bool abandoned = false;
	bool waited = false;
};

static std::map<const AdhocSocket *, std::shared_ptr<RelayConnectState>> relayConnects;
static std::mutex relayConnectWorkerMutex;
static std::condition_variable relayConnectWorkerCv;
static int relayConnectWorkerCount = 0;

static bool relayConnectAborted(void *arg) {
	return static_cast<RelayConnectState *>(arg)->cancel.load();
}

static void relayConnectWorkerFinished() {
	bool last;
	{
		std::lock_guard<std::mutex> lock(relayConnectWorkerMutex);
		last = --relayConnectWorkerCount == 0;
	}
	if (last) {
		relayConnectWorkerCv.notify_all();
	}
}

void WaitForRelayConnectThreads() {
	std::unique_lock<std::mutex> lock(relayConnectWorkerMutex);
	if (relayConnectWorkerCount > 0) {
		INFO_LOG(Log::sceNet, "Relay: waiting for %d PTP connect thread(s)", relayConnectWorkerCount);
		relayConnectWorkerCv.wait(lock, [] { return relayConnectWorkerCount == 0; });
	}
}

// Moves a completed connect's handle into the socket.
static bool takeRelayConnectedHandle(AdhocSocket *sock) {
	if (sock->postofficeHandle != NULL) {
		return true;
	}
	auto it = relayConnects.find(sock);
	if (it == relayConnects.end()) {
		return false;
	}
	std::shared_ptr<RelayConnectState> state = it->second;
	void *handle = nullptr;
	{
		std::lock_guard<std::mutex> lock(state->mutex);
		if (state->done && state->handle != NULL) {
			handle = state->handle;
			state->handle = nullptr;
		}
	}
	if (handle == NULL) {
		return false;
	}
	relayConnects.erase(it);
	sock->postofficeHandle = handle;
	sock->connectThreadDone = true;
	sock->connectThreadResult = 0;
	ERROR_LOG(Log::sceNet, "RelayDiag: PTP connect completed lport=%u pport=%u peer=%s handle=%p", sock->data.ptp.lport, sock->data.ptp.pport, mac2str(&sock->data.ptp.paddr).c_str(), handle);
	return true;
}

static void abandonRelayConnect(AdhocSocket *sock) {
	auto it = relayConnects.find(sock);
	if (it == relayConnects.end()) {
		return;
	}
	std::shared_ptr<RelayConnectState> state = it->second;
	relayConnects.erase(it);
	void *handle = nullptr;
	bool done = false;
	{
		std::lock_guard<std::mutex> lock(state->mutex);
		done = state->done;
		state->abandoned = true;
		state->cancel.store(true);
		if (state->handle != NULL) {
			handle = state->handle;
			state->handle = nullptr;
		}
	}
	ERROR_LOG(Log::sceNet, "RelayDiag: abandoning PTP connect lport=%u pport=%u peer=%s done=%d handle=%p", sock->data.ptp.lport, sock->data.ptp.pport, mac2str(&sock->data.ptp.paddr).c_str(), done ? 1 : 0, handle);
	if (handle != NULL) {
		ptp_close(handle);
	}
}

void RelayTransport::CloseHostSocket(AdhocSocket *sock) {
	if (sock->type == SOCK_PTP) {
		ERROR_LOG(Log::sceNet, "RelayDiag: CloseHostSocket PTP id=%d lport=%u pport=%u state=%d peer=%s handle=%p", sock->data.ptp.id, sock->data.ptp.lport, sock->data.ptp.pport, sock->data.ptp.state, mac2str(&sock->data.ptp.paddr).c_str(), sock->postofficeHandle);
		abandonRelayConnect(sock);
		void *socket = sock->postofficeHandle;
		if (socket != NULL) {
			if (sock->data.ptp.state == ADHOC_PTP_STATE_LISTEN) {
				ptp_listen_close(socket);
			} else {
				ptp_close(socket);
			}
		}
		closeRelayBacklog(sock);
		closeRelayPtpQueue(sock);
	} else {
		if (sock->postofficeHandle != NULL) {
			pdp_delete(sock->postofficeHandle);
		}
	}
}

static void handle_relay_connect_failure() {
	auto n = GetI18NCategory(I18NCat::NETWORKING);
	if (!trackingRelayFailure) {
		trackingRelayFailure = true;
		relayLastFailure = std::chrono::steady_clock::now();
	}
	int been_failing_since_sec = (std::chrono::steady_clock::now() - relayLastFailure) / std::chrono::seconds(1);
	if (been_failing_since_sec < RELAY_FAILURE_DISABLE_THRESHOLD_SEC) {
		g_OSD.Show(OSDType::MESSAGE_ERROR, n->T("Failed connecting to relay server"), 4.0f, "relay_status");
	} else {
		g_OSD.Show(OSDType::MESSAGE_ERROR, ApplySafeSubstitutions(n->T("Failed connecting to relay server for %1 seconds, relay disabled"), RELAY_FAILURE_DISABLE_THRESHOLD_SEC), 10.0f, "relay_status");
		relayDisabled = true;
	}
}

static void handle_relay_connect_success() {
	auto n = GetI18NCategory(I18NCat::NETWORKING);
	if (trackingRelayFailure) {
		g_OSD.Show(OSDType::MESSAGE_SUCCESS, n->T("Connection to relay has recovered"), 2.0f, "relay_status");
	}
	if (relayFirstConnect) {
		g_OSD.Show(OSDType::MESSAGE_SUCCESS, n->T("Connected to relay"), 2.0f, "relay_status");
		relayFirstConnect = false;
	}
	trackingRelayFailure = false;
}

static void *pdp_postoffice_recover(int idx) {
	if (relayDisabled) {
		return NULL;
	}

	AdhocSocket *internal = adhocSockets[idx];
	if (internal->postofficeHandle != NULL) {
		return internal->postofficeHandle;
	}

	INFO_LOG(Log::sceNet, "%s: recovering pdp socket id %d", __func__, idx + 1);

	struct aemu_postoffice_sock_addr addr;
	auto server_ip = GetAdhocServerIP();
	addr.addr = server_ip.in.sin_addr.s_addr;
	addr.port = htons(AEMU_POSTOFFICE_PORT);

	SceNetEtherAddr local_mac;
	getLocalMac(&local_mac);

	int state;
	internal->postofficeHandle = pdp_create_v4(&addr, (const char *)&local_mac, offset_port_simple(internal->data.pdp.lport), netAdhocUseUdp, internal->postofficePdpEnetReliable, NULL, NULL, &state);
	if (state != AEMU_POSTOFFICE_CLIENT_OK) {
		ERROR_LOG(Log::sceNet, "%s: failed creating pdp socket on aemu postoffice library, %d", __func__, state);
		handle_relay_connect_failure();
	} else {
		handle_relay_connect_success();
	}

	INFO_LOG(Log::sceNet, "%s: pdp recovery for id %d: %p", __func__, idx + 1, internal->postofficeHandle);
	return internal->postofficeHandle;
}

static int pdp_recv_postoffice(int idx, SceNetEtherAddr *saddr, uint16_t *sport, void *data, int *len) {
	AdhocSocket *internal = adhocSockets[idx];
	void *pdp_sock = pdp_postoffice_recover(idx);
	if (pdp_sock == NULL) {
		return SOCKET_ERROR;
	}

	int sport_copy = 0;
	SceNetEtherAddr saddr_copy = {0};
	int len_copy = *len;

	int pdp_recv_status = pdp_recv(pdp_sock, (char *)&saddr_copy, &sport_copy, (char *)data, &len_copy, true);
	if (pdp_recv_status == AEMU_POSTOFFICE_CLIENT_SESSION_DEAD) {
		handle_relay_connect_failure();
		pdp_delete(internal->postofficeHandle);
		internal->postofficeHandle = NULL;
		return SOCKET_ERROR;
	}
	if (pdp_recv_status == AEMU_POSTOFFICE_CLIENT_SESSION_WOULD_BLOCK) {
		return SOCKET_ERROR;
	}
	// Out of the group, nothing from anyone else reaches us (pspautotests net/adhoc/pair/vanish).
	if (offAdhocNetwork() && !isLocalMac(&saddr_copy)) {
		return SOCKET_ERROR;
	}

	*len = len_copy;
	if (saddr != NULL) {
		*saddr = saddr_copy;
	}
	if (sport != NULL) {
		*sport = reverse_port_simple(sport_copy);
	}
	return 0;
}

bool RelayTransport::PdpTakeDatagram(int id, SceNetEtherAddr *mac, uint16_t *port, std::vector<u8> &data) {
	static char buf[AEMU_POSTOFFICE_PDP_BLOCK_MAX];
	int len = sizeof(buf);
	if (pdp_recv_postoffice(id - 1, mac, port, buf, &len) != 0) {
		return false;
	}
	data.assign(buf, buf + len);
	return true;
}

static int pdp_send_postoffice(int idx, const SceNetEtherAddr *daddr, uint16_t dport, const void *data, int len) {
	// Out of the group, it goes into the air and reaches nobody (pspautotests net/adhoc/pair/vanish),
	// whether or not the relay session is up.
	if (offAdhocNetwork() && !isLocalMac(daddr)) {
		return 0;
	}

	AdhocSocket *internal = adhocSockets[idx];
	void *pdp_sock = pdp_postoffice_recover(idx);
	if (pdp_sock == NULL) {
		return SOCKET_ERROR;
	}

	SceNetEtherAddr fixed_daddr = *daddr;
	fixGameMac(&fixed_daddr);

	int pdp_send_status = pdp_send(pdp_sock, (const char *)&fixed_daddr, offset_port_simple(dport), (char *)data, len, true);
	if (pdp_send_status == AEMU_POSTOFFICE_CLIENT_SESSION_DEAD) {
		handle_relay_connect_failure();
		pdp_delete(internal->postofficeHandle);
		internal->postofficeHandle = NULL;
		return SOCKET_ERROR;
	}
	if (pdp_send_status == AEMU_POSTOFFICE_CLIENT_SESSION_WOULD_BLOCK) {
		return SOCKET_ERROR;
	}
	if (pdp_send_status == AEMU_POSTOFFICE_CLIENT_OUT_OF_MEMORY) {
		// this is pretty critical
		ERROR_LOG(Log::sceNet, "%s: critical: huge client buf %d what is going on please fix", __func__, len);
	}
	return 0;
}

int RelayTransport::PdpSendTo(int id, const SceNetEtherAddr *mac, uint16_t dport, const sockaddr_in &target, const void *data, int len, int *error) {
	if (pdp_send_postoffice(id - 1, mac, dport, data, len) == 0) {
		return len;
	}
	*error = EAGAIN;
	return SOCKET_ERROR;
}

// Blocks received from the relay are queued and released at the PSP's block spacing. Drain the relay
// into this queue past the socket's buffer size, so a slow reader does not leave the last blocks in TCP
// or on the relay when the sender closes. The bound still keeps a receiver that never reads from
// buffering without limit.
static const size_t RELAY_PTP_QUEUE_LIMIT_BYTES = 16 * 1024 * 1024;

struct RelayPtpBlock {
	std::vector<u8> data;
	u64 readableAt;
};

struct RelayPtpQueue {
	std::deque<RelayPtpBlock> blocks;
	size_t offset = 0; // already read from the first block
	size_t bytes = 0; // left in all of them
	u64 lastReadableAt = 0;
	bool offNetworkLogged = false;
	bool deadLogged = false;
	bool firstBlockLogged = false;
	// Temporary Game Sharing diagnostics.
	u64 arrivedBytes = 0;
	u64 readBytes = 0;
	u64 sentBytes = 0;
	u64 sendCalls = 0;
	u64 sendWouldBlocks = 0;
	u64 recvCalls = 0;
	u64 readCalls = 0;
	u64 statCalls = 0;
	int lastRecvLen = 0;
	double lastStatusLogAt = 0.0;
	bool firstRecvLogged = false;
	bool firstReadLogged = false;
	bool fullLogged = false;
	bool sendBlockedLogged = false;
};

static std::map<const AdhocSocket *, RelayPtpQueue> relayPtpQueues;

static int ptp_send_postoffice(int idx, const void *data, int *len) {
	// Out of the group, the send succeeds and the data goes nowhere (pspautotests net/adhoc/pair/vanish),
	// whatever became of the relay meanwhile.
	if (offAdhocNetwork()) {
		AdhocSocket *internal = adhocSockets[idx];
		RelayPtpQueue &queue = relayPtpQueues[internal];
		if (!queue.offNetworkLogged) {
			queue.offNetworkLogged = true;
			ERROR_LOG(Log::sceNet, "RelayDiag: PTP send dropped by off-network id=%d lport=%u pport=%u peer=%s state=%d len=%d", idx + 1, internal->data.ptp.lport, internal->data.ptp.pport, mac2str(&internal->data.ptp.paddr).c_str(), internal->data.ptp.state, *len);
		}
		return 0;
	}

	if (relayDisabled) {
		ERROR_LOG(Log::sceNet, "RelayDiag: PTP send failed by disabled relay id=%d lport=%u len=%d", idx + 1, adhocSockets[idx]->data.ptp.lport, *len);
		return SOCKET_ERROR;
	}

	AdhocSocket *internal = adhocSockets[idx];

	if (internal->postofficeHandle == NULL) {
		// this should only happen on ptp_open sockets, where ptp_connect is still in progress on another thread
		return SCE_NET_ADHOC_ERROR_WOULD_BLOCK;
	}

	if (ptpPeerGone(internal)) {
		ERROR_LOG(Log::sceNet, "RelayDiag: PTP send failed because peer left id=%d lport=%u pport=%u peer=%s len=%d", idx + 1, internal->data.ptp.lport, internal->data.ptp.pport, mac2str(&internal->data.ptp.paddr).c_str(), *len);
		return SOCKET_ERROR;
	}

	if (*len > AEMU_POSTOFFICE_PTP_BLOCK_MAX) {
		// force fragmentation for giant sends
		*len = AEMU_POSTOFFICE_PTP_BLOCK_MAX;
	}

	RelayPtpQueue &queue = relayPtpQueues[internal];
	int ptp_send_status = ptp_send(internal->postofficeHandle, (const char *)data, *len, true);
	if (ptp_send_status == AEMU_POSTOFFICE_CLIENT_OK) {
		ptpNoteSend(internal, *len);
		queue.sentBytes += (u64)*len;
		queue.sendCalls++;
		if (queue.sendCalls == 1) {
			ERROR_LOG(Log::sceNet, "RelayDiag: PTP send first send id=%d lport=%u pport=%u peer=%s len=%d buf=%u", internal->data.ptp.id, internal->data.ptp.lport, internal->data.ptp.pport, mac2str(&internal->data.ptp.paddr).c_str(), *len, (unsigned)internal->buffer_size);
		}
	}
	if (ptp_send_status == AEMU_POSTOFFICE_CLIENT_SESSION_DEAD) {
		// the session is dead, need to be reflected to the other side
		// this is not necessarily a relay failure, could simply be the other side disconnecting
		//handle_relay_connect_failure();
		ERROR_LOG(Log::sceNet, "RelayDiag: PTP send saw dead session id=%d lport=%u pport=%u peer=%s len=%d handle=%p", idx + 1, internal->data.ptp.lport, internal->data.ptp.pport, mac2str(&internal->data.ptp.paddr).c_str(), *len, internal->postofficeHandle);
		return SOCKET_ERROR;
	}
	if (ptp_send_status == AEMU_POSTOFFICE_CLIENT_SESSION_WOULD_BLOCK) {
		queue.sendWouldBlocks++;
		if (!queue.sendBlockedLogged) {
			queue.sendBlockedLogged = true;
			ERROR_LOG(Log::sceNet, "RelayDiag: PTP send would block id=%d lport=%u pport=%u peer=%s len=%d sent=%llu calls=%llu wouldBlocks=%llu buf=%u", internal->data.ptp.id, internal->data.ptp.lport, internal->data.ptp.pport, mac2str(&internal->data.ptp.paddr).c_str(), *len, (unsigned long long)queue.sentBytes, (unsigned long long)queue.sendCalls, (unsigned long long)queue.sendWouldBlocks, (unsigned)internal->buffer_size);
		}
		return SCE_NET_ADHOC_ERROR_WOULD_BLOCK;
	}
	if (ptp_send_status == AEMU_POSTOFFICE_CLIENT_OUT_OF_MEMORY) {
		// this is pretty critical
		ERROR_LOG(Log::sceNet, "%s: critical: huge client buf %d what is going on please fix", __func__, len ? *len : 0);
	}

	return 0;
}

int RelayTransport::PtpSendNow(int id, const char *data, int len) {
	int result = ptp_send_postoffice(id - 1, data, &len);
	if (result == 0) {
		return len;
	}
	return result == SCE_NET_ADHOC_ERROR_WOULD_BLOCK ? 0 : -1;
}

// A PSP's back-to-back PTP sends arrive about a millisecond apart, 0.95 ms plus 0.65 us a byte, so a receiver
// polling fast reads them one at a time; once they have all arrived they come back together (pspautotests
// net/adhoc/pair/ptpsegments, ptpmsg). Capcom Classics Collection Reloaded's Street Fighter II needs the
// split. So the relay session runs in block boundary mode, each block it hands over is queued here, and a
// block becomes readable no earlier than the previous one plus that gap, counted from when it arrived (the
// 1 ms poll takes blocks as they come).
static void closeRelayPtpQueue(const AdhocSocket *sock) {
	relayPtpQueues.erase(sock);
}

static int relayPtpDead(AdhocSocket *sock, RelayPtpQueue &queue, const char *where) {
	if (!queue.deadLogged) {
		queue.deadLogged = true;
		ERROR_LOG(Log::sceNet, "RelayDiag: PTP session dead where=%s id=%d lport=%u pport=%u peer=%s state=%d handle=%p queued=%zu blocks=%zu inGroup=%d", where, sock->data.ptp.id, sock->data.ptp.lport, sock->data.ptp.pport, mac2str(&sock->data.ptp.paddr).c_str(), sock->data.ptp.state, sock->postofficeHandle, queue.bytes, queue.blocks.size(), offAdhocNetwork() ? 0 : 1);
	}
	return AEMU_POSTOFFICE_CLIENT_SESSION_DEAD;
}

// Takes the blocks that have arrived. Returns AEMU_POSTOFFICE_CLIENT_SESSION_DEAD once the session has ended.
static int fillRelayPtpQueue(AdhocSocket *sock) {
	RelayPtpQueue &queue = relayPtpQueues[sock];
	size_t limit = std::max<size_t>((size_t)sock->buffer_size, RELAY_PTP_QUEUE_LIMIT_BYTES);
	while (queue.bytes < limit) {
		int next = ptp_peek_next_size(sock->postofficeHandle);
		if (next == AEMU_POSTOFFICE_CLIENT_SESSION_DEAD) {
			return relayPtpDead(sock, queue, "peek");
		}
		if (next <= 0) {
			break;
		}
		RelayPtpBlock block;
		block.data.resize(next);
		int len = next;
		int result = ptp_recv(sock->postofficeHandle, (char *)block.data.data(), &len, true);
		if (result == AEMU_POSTOFFICE_CLIENT_SESSION_DEAD) {
			return relayPtpDead(sock, queue, "recv");
		}
		if (result != AEMU_POSTOFFICE_CLIENT_OK) {
			break;
		}
		block.data.resize(len);
		u64 now = CoreTiming::GetGlobalTimeUsScaled();
		block.readableAt = now;
		if (queue.lastReadableAt != 0) {
			block.readableAt = std::max(now, queue.lastReadableAt + 950 + (u64)len * 13 / 20);
		}
		queue.lastReadableAt = block.readableAt;
		queue.bytes += len;
		queue.arrivedBytes += (u64)len;
		if (!queue.firstBlockLogged) {
			queue.firstBlockLogged = true;
			ERROR_LOG(Log::sceNet, "RelayDiag: first PTP block arrived id=%d lport=%u pport=%u peer=%s len=%d", sock->data.ptp.id, sock->data.ptp.lport, sock->data.ptp.pport, mac2str(&sock->data.ptp.paddr).c_str(), len);
		}
		queue.blocks.push_back(std::move(block));
	}
	if (queue.bytes >= limit && !queue.fullLogged) {
		queue.fullLogged = true;
		ERROR_LOG(Log::sceNet, "RelayDiag: PTP recv queue full id=%d lport=%u pport=%u peer=%s queued=%zu blocks=%zu limit=%zu arrived=%llu read=%llu recvCalls=%llu", sock->data.ptp.id, sock->data.ptp.lport, sock->data.ptp.pport, mac2str(&sock->data.ptp.paddr).c_str(), queue.bytes, queue.blocks.size(), limit, (unsigned long long)queue.arrivedBytes, (unsigned long long)queue.readBytes, (unsigned long long)queue.recvCalls);
	}
	return 0;
}

static size_t relayPtpReadable(const RelayPtpQueue &queue) {
	u64 now = CoreTiming::GetGlobalTimeUsScaled();
	size_t bytes = 0;
	for (const RelayPtpBlock &block : queue.blocks) {
		if (block.readableAt > now) {
			break;
		}
		bytes += block.data.size();
	}
	// Less what's already been read from the first one.
	return bytes == 0 ? 0 : bytes - queue.offset;
}

static int ptp_recv_postoffice(int idx, void *data, int *len) {
	// Out of the group, nothing arrives, and the connection doesn't fail either (pspautotests
	// net/adhoc/pair/vanish), whatever became of the relay meanwhile.
	if (offAdhocNetwork()) {
		AdhocSocket *internal = adhocSockets[idx];
		RelayPtpQueue &queue = relayPtpQueues[internal];
		if (!queue.offNetworkLogged) {
			queue.offNetworkLogged = true;
			ERROR_LOG(Log::sceNet, "RelayDiag: PTP recv blocked by off-network id=%d lport=%u pport=%u peer=%s state=%d len=%d", idx + 1, internal->data.ptp.lport, internal->data.ptp.pport, mac2str(&internal->data.ptp.paddr).c_str(), internal->data.ptp.state, *len);
		}
		return SCE_NET_ADHOC_ERROR_WOULD_BLOCK;
	}

	if (relayDisabled) {
		ERROR_LOG(Log::sceNet, "RelayDiag: PTP recv failed by disabled relay id=%d lport=%u", idx + 1, adhocSockets[idx]->data.ptp.lport);
		return SOCKET_ERROR;
	}

	AdhocSocket *internal = adhocSockets[idx];

	if (internal->postofficeHandle == NULL) {
		// this should only happen on ptp_open sockets, where ptp_connect is still in progress on another thread
		return SCE_NET_ADHOC_ERROR_WOULD_BLOCK;
	}

	if (ptpPeerGone(internal)) {
		ERROR_LOG(Log::sceNet, "RelayDiag: PTP recv failed because peer left id=%d lport=%u pport=%u peer=%s", idx + 1, internal->data.ptp.lport, internal->data.ptp.pport, mac2str(&internal->data.ptp.paddr).c_str());
		return SOCKET_ERROR;
	}

	RelayPtpQueue &queue = relayPtpQueues[internal];
	queue.recvCalls++;
	queue.lastRecvLen = *len;
	if (!queue.firstRecvLogged) {
		queue.firstRecvLogged = true;
		ERROR_LOG(Log::sceNet, "RelayDiag: PTP recv first call id=%d lport=%u pport=%u peer=%s state=%d len=%d queued=%zu blocks=%zu", internal->data.ptp.id, internal->data.ptp.lport, internal->data.ptp.pport, mac2str(&internal->data.ptp.paddr).c_str(), internal->data.ptp.state, *len, queue.bytes, queue.blocks.size());
	}
	int fill = fillRelayPtpQueue(internal);
	size_t readable = relayPtpReadable(queue);
	if (readable == 0) {
		// What arrived before the other side closed is still delivered (pspautotests net/adhoc/pair/ptpclose).
		if (fill == AEMU_POSTOFFICE_CLIENT_SESSION_DEAD && queue.bytes == 0) {
			ERROR_LOG(Log::sceNet, "RelayDiag: PTP recv returning disconnected id=%d lport=%u pport=%u peer=%s queued=%zu blocks=%zu", idx + 1, internal->data.ptp.lport, internal->data.ptp.pport, mac2str(&internal->data.ptp.paddr).c_str(), queue.bytes, queue.blocks.size());
			return SOCKET_ERROR;
		}
		return SCE_NET_ADHOC_ERROR_WOULD_BLOCK;
	}

	size_t want = std::min((size_t)std::max(*len, 0), readable);
	size_t copied = 0;
	while (copied < want) {
		RelayPtpBlock &block = queue.blocks.front();
		size_t n = std::min(want - copied, block.data.size() - queue.offset);
		memcpy((u8 *)data + copied, block.data.data() + queue.offset, n);
		copied += n;
		queue.offset += n;
		queue.bytes -= n;
		if (queue.offset == block.data.size()) {
			queue.blocks.pop_front();
			queue.offset = 0;
		}
	}
	*len = (int)copied;
	queue.readBytes += (u64)copied;
	queue.readCalls++;
	if (!queue.firstReadLogged) {
		queue.firstReadLogged = true;
		ERROR_LOG(Log::sceNet, "RelayDiag: PTP recv first read id=%d lport=%u pport=%u peer=%s len=%zu queued=%zu blocks=%zu arrived=%llu", internal->data.ptp.id, internal->data.ptp.lport, internal->data.ptp.pport, mac2str(&internal->data.ptp.paddr).c_str(), copied, queue.bytes, queue.blocks.size(), (unsigned long long)queue.arrivedBytes);
	}
	return 0;
}

int RelayTransport::DoBlockingPtpRecv(AdhocSocketRequest &req, s64 &result) {
	auto* sock = adhocSockets[req.id - 1];
	auto& ptpsocket = sock->data.ptp;
	int ret = ptp_recv_postoffice(req.id - 1, req.buffer, req.length);
	if (ret == 0) {
		// we got data
		result = 0;
		return 0;
	}
	if (ret == SOCKET_ERROR) {
		// the socket died, let the game know
		ERROR_LOG(Log::sceNet, "RelayDiag: blocking PTP recv disconnected id=%d lport=%u pport=%u peer=%s state=%d handle=%p elapsed=%llu timeout=%u", req.id, ptpsocket.lport, ptpsocket.pport, mac2str(&ptpsocket.paddr).c_str(), ptpsocket.state, sock->postofficeHandle, static_cast<unsigned long long>(CoreTiming::GetGlobalTimeUs() - req.startTime), req.timeout);
		ptpsocket.state = ADHOC_PTP_STATE_CLOSED;
		result = SCE_NET_ADHOC_ERROR_DISCONNECTED;
		return 0;
	}

	// SCE_NET_ADHOC_ERROR_WOULD_BLOCK
	u64 now = CoreTiming::GetGlobalTimeUs();
	if (req.timeout == 0 || now - req.startTime <= req.timeout) {
		return -1;
	}
	ERROR_LOG(Log::sceNet, "RelayDiag: blocking PTP recv timed out id=%d lport=%u pport=%u peer=%s state=%d elapsed=%llu timeout=%u", req.id, ptpsocket.lport, ptpsocket.pport, mac2str(&ptpsocket.paddr).c_str(), ptpsocket.state, static_cast<unsigned long long>(now - req.startTime), req.timeout);
	result = SCE_NET_ADHOC_ERROR_TIMEOUT;
	DEBUG_LOG(Log::sceNet, "sceNetAdhocPtpRecv[%i]: Socket Error (%i)", req.id, EAGAIN);
	return 0;
}

static void *ptp_listen_postoffice_recover(int idx) {
	if (relayDisabled) {
		return NULL;
	}

	AdhocSocket *internal = adhocSockets[idx];
	if (internal->postofficeHandle != NULL) {
		return internal->postofficeHandle;
	}

	INFO_LOG(Log::sceNet, "%s: recovering ptp listen socket id %d", __func__, idx + 1);

	struct aemu_postoffice_sock_addr addr;
	auto server_ip = GetAdhocServerIP();
	addr.addr = server_ip.in.sin_addr.s_addr;
	addr.port = htons(AEMU_POSTOFFICE_PORT);

	int state;
	internal->postofficeHandle = ptp_listen_v4(&addr, (const char*)&internal->data.ptp.laddr, internal->data.ptp.lport + portOffset, netAdhocUseUdp, NULL, NULL, &state);

	if (state != AEMU_POSTOFFICE_CLIENT_OK) {
		ERROR_LOG(Log::sceNet, "%s: failed recovering ptp listen socket, %d", __func__, state);
		handle_relay_connect_failure();
	} else {
		handle_relay_connect_success();
	}

	INFO_LOG(Log::sceNet, "%s: ptp listen recovery for id %d: %p", __func__, idx + 1, internal->postofficeHandle);

	return internal->postofficeHandle;
}

// A PSP completes a connect to a listener by itself, without the game calling Accept, up to the
// listener's backlog (pspautotests net/adhoc/pair/ptppoll, pair/ptpclose). The relay only answers the
// connecting side once the listening side accepts, so connections are accepted from the relay into this
// queue as they arrive, and PtpAccept takes them from it.
struct RelayPendingConnection {
	void *handle;
	SceNetEtherAddr mac;
	int port;
};

struct RelayBacklog {
	int size = 1;
	std::deque<RelayPendingConnection> pending;
};

static std::map<const AdhocSocket *, RelayBacklog> relayBacklogs;
static double lastRelayAcceptErrorTime = 0.0;
static int lastRelayAcceptErrorState = 0;

// Drops connections whose peer has gone while they wait in the backlog. A dead one would otherwise
// fill the listener's only slot or be handed to the game as an established connection, which then
// fails on its first receive.
static void pruneRelayBacklog(RelayBacklog &backlog) {
	for (auto it = backlog.pending.begin(); it != backlog.pending.end(); ) {
		if (ptp_is_dead(it->handle)) {
			ERROR_LOG(Log::sceNet, "RelayDiag: dropping dead pending PTP connection handle=%p peer=%s port=%u", it->handle, mac2str(&it->mac).c_str(), reverse_port_simple(it->port));
			ptp_close(it->handle);
			it = backlog.pending.erase(it);
		} else {
			++it;
		}
	}
}

// Accepts what the relay has for a listener, while there's room in its backlog.
static void fillRelayBacklog(int idx) {
	AdhocSocket *listener = adhocSockets[idx];
	if (listener == NULL || listener->type != SOCK_PTP || listener->data.ptp.state != ADHOC_PTP_STATE_LISTEN) {
		return;
	}
	RelayBacklog &backlog = relayBacklogs[listener];
	pruneRelayBacklog(backlog);
	if (listener->postofficeHandle != NULL && ptp_listen_is_dead(listener->postofficeHandle)) {
		ERROR_LOG(Log::sceNet, "RelayDiag: PTP listener id=%d lport=%u died, recreating (backlog=%zu/%d)", idx + 1, listener->data.ptp.lport, backlog.pending.size(), backlog.size);
		ptp_listen_close(listener->postofficeHandle);
		listener->postofficeHandle = NULL;
	}
	while ((int)backlog.pending.size() < backlog.size) {
		void *ptp_listen_socket = ptp_listen_postoffice_recover(idx);
		if (ptp_listen_socket == NULL) {
			return;
		}
		int state = 0;
		RelayPendingConnection connection = {};
		connection.handle = ptp_accept(ptp_listen_socket, (char *)&connection.mac, &connection.port, true, true, NULL, NULL, &state);
		if (connection.handle == NULL) {
			if (state == AEMU_POSTOFFICE_CLIENT_SESSION_DEAD) {
				ERROR_LOG(Log::sceNet, "RelayDiag: PTP accept saw dead listener id=%d lport=%u handle=%p backlog=%zu/%d", idx + 1, listener->data.ptp.lport, listener->postofficeHandle, backlog.pending.size(), backlog.size);
				handle_relay_connect_failure();
				ptp_listen_close(listener->postofficeHandle);
				listener->postofficeHandle = NULL;
			} else if (state != AEMU_POSTOFFICE_CLIENT_SESSION_WOULD_BLOCK) {
				double now = time_now_d();
				if (state != lastRelayAcceptErrorState || now - lastRelayAcceptErrorTime >= 1.0) {
					ERROR_LOG(Log::sceNet, "RelayDiag: PTP accept failed id=%d lport=%u state=%d handle=%p backlog=%zu/%d", idx + 1, listener->data.ptp.lport, state, listener->postofficeHandle, backlog.pending.size(), backlog.size);
					lastRelayAcceptErrorTime = now;
					lastRelayAcceptErrorState = state;
				}
			}
			if (state == AEMU_POSTOFFICE_CLIENT_OUT_OF_MEMORY) {
				// pretty critical here
				ERROR_LOG(Log::sceNet, "%s: aemu_postoffice ran out of memory to accept a new connection", __func__);
			}
			return;
		}
		lastRelayAcceptErrorState = 0;
		handle_relay_connect_success();
		ERROR_LOG(Log::sceNet, "RelayDiag: PTP accepted pending connection id=%d lport=%u peer=%s:%u handle=%p backlog=%zu/%d", idx + 1, listener->data.ptp.lport, mac2str(&connection.mac).c_str(), reverse_port_simple(connection.port), connection.handle, backlog.pending.size() + 1, backlog.size);
		backlog.pending.push_back(connection);
	}
}

// Closes the connections a listener accepted that the game never took.
static void closeRelayBacklog(const AdhocSocket *listener) {
	auto it = relayBacklogs.find(listener);
	if (it == relayBacklogs.end()) {
		return;
	}
	if (!it->second.pending.empty()) {
		ERROR_LOG(Log::sceNet, "RelayDiag: closing PTP listen backlog lport=%u with %zu unconsumed connection(s)", listener->data.ptp.lport, it->second.pending.size());
	}
	for (auto &connection : it->second.pending) {
		ERROR_LOG(Log::sceNet, "RelayDiag: closing unconsumed accepted PTP connection handle=%p peer=%s:%u", connection.handle, mac2str(&connection.mac).c_str(), reverse_port_simple(connection.port));
		ptp_close(connection.handle);
	}
	relayBacklogs.erase(it);
}

// The peer closed the connection, or the relay lost it. (A PSP's poll then reports DISCONNECT, pspautotests
// net/adhoc/poll.)
bool RelayTransport::PtpPeerClosed(AdhocSocket *sock) {
	return sock->postofficeHandle != NULL && ptp_is_dead(sock->postofficeHandle);
}

static void fillRelayBacklogs() {
	for (int i = 0; i < MAX_SOCKET; i++) {
		AdhocSocket *sock = adhocSockets[i];
		if (sock != NULL && sock->type == SOCK_PTP && sock->data.ptp.state == ADHOC_PTP_STATE_LISTEN) {
			fillRelayBacklog(i);
		}
	}
}

// Whether a PTP connect the emulation hasn't waited for yet is still going. With markWaited, notes that it
// has now.
static bool relayConnectInFlight(bool markWaited = false) {
	bool found = false;
	for (int i = 0; i < MAX_SOCKET; i++) {
		AdhocSocket *sock = adhocSockets[i];
		if (sock == NULL || sock->type != SOCK_PTP) {
			continue;
		}
		auto it = relayConnects.find(sock);
		if (it == relayConnects.end()) {
			continue;
		}
		std::lock_guard<std::mutex> lock(it->second->mutex);
		if (!it->second->done && !it->second->waited) {
			found = true;
			if (markWaited) {
				it->second->waited = true;
			}
		}
	}
	return found;
}

// How long the emulation waits for a PTP connect through the relay, in real time.
static const double RELAY_CONNECT_WAIT_SECONDS = 1.0;

void RelayTransport::Poll() {
	fillRelayBacklogs();
	for (int i = 0; i < MAX_SOCKET; i++) {
		AdhocSocket *sock = adhocSockets[i];
		if (sock != NULL && sock->type == SOCK_PTP && sock->data.ptp.state == ADHOC_PTP_STATE_ESTABLISHED && sock->postofficeHandle != NULL) {
			fillRelayPtpQueue(sock);
			RelayPtpQueue &queue = relayPtpQueues[sock];
			double now = time_now_d();
			if (queue.lastStatusLogAt == 0.0 || now - queue.lastStatusLogAt >= 1.0) {
				queue.lastStatusLogAt = now;
				ERROR_LOG(Log::sceNet, "RelayDiag: PTP status id=%d lport=%u pport=%u peer=%s buf=%u queued=%zu blocks=%zu arrived=%llu read=%llu recvCalls=%llu readCalls=%llu statCalls=%llu sent=%llu sendCalls=%llu wouldBlocks=%llu reqLen=%d inGroup=%d", sock->data.ptp.id, sock->data.ptp.lport, sock->data.ptp.pport, mac2str(&sock->data.ptp.paddr).c_str(), (unsigned)sock->buffer_size, queue.bytes, queue.blocks.size(), (unsigned long long)queue.arrivedBytes, (unsigned long long)queue.readBytes, (unsigned long long)queue.recvCalls, (unsigned long long)queue.readCalls, (unsigned long long)queue.statCalls, (unsigned long long)queue.sentBytes, (unsigned long long)queue.sendCalls, (unsigned long long)queue.sendWouldBlocks, queue.lastRecvLen, offAdhocNetwork() ? 0 : 1);
			}
		}
	}

	// A connect takes a few round trips through the relay, in real time, and the PSP has an opened
	// connection up a few ms after PtpOpen (pspautotests net/adhoc/pair/ptppoll). So wait for it here, at
	// most a millisecond of emulated time after it started, instead of letting the emulation speed decide
	// when the game sees it. The listener may be on this console, so keep accepting meanwhile.
	if (!relayConnectInFlight()) {
		return;
	}
	// The connect completes when the other side accepts, so other instances kept in step with this one
	// mustn't wait for it meanwhile.
	InstanceSyncStandAside(true);
	double start = time_now_d();
	while (relayConnectInFlight()) {
		if (time_now_d() - start > RELAY_CONNECT_WAIT_SECONDS) {
			ERROR_LOG(Log::sceNet, "RelayDiag: PTP connect took over %.1f s, no longer waiting for it", RELAY_CONNECT_WAIT_SECONDS);
			relayConnectInFlight(true);
			break;
		}
		sleep_ms(1, "relay-connect");
		fillRelayBacklogs();
	}
	InstanceSyncStandAside(false);
}

static int ptp_accept_postoffice(int idx, SceNetEtherAddr *saddr, uint16_t *sport) {
	fillRelayBacklog(idx);
	AdhocSocket *listener = adhocSockets[idx];
	if (listener == NULL) {
		return SCE_NET_ADHOC_ERROR_WOULD_BLOCK;
	}
	RelayBacklog &backlog = relayBacklogs[listener];
	pruneRelayBacklog(backlog);
	if (backlog.pending.empty()) {
		return SCE_NET_ADHOC_ERROR_WOULD_BLOCK;
	}
	void *new_ptp_socket = backlog.pending.front().handle;
	SceNetEtherAddr mac_cpy = backlog.pending.front().mac;
	int port_cpy = backlog.pending.front().port;
	backlog.pending.pop_front();
	AdhocSocket *internal = (AdhocSocket *)malloc(sizeof(AdhocSocket));
	if (internal == NULL) {
		ERROR_LOG(Log::sceNet, "%s: critical: ran out of heap memory while accepting new connection", __func__);
		ptp_close(new_ptp_socket);
		return SCE_NET_ADHOC_ERROR_WOULD_BLOCK;
	}
	memset(internal, 0, sizeof(AdhocSocket));
	internal->retry_interval = adhocSockets[idx]->retry_interval;
	internal->retry_count = adhocSockets[idx]->retry_count;
	internal->attemptCount = 1; // Connected, so a closed socket reports DISCONNECTED (as the native accept does)

	internal->type = SOCK_PTP;
	internal->postofficeHandle = new_ptp_socket;
	internal->data.ptp.laddr = adhocSockets[idx]->data.ptp.laddr;
	internal->data.ptp.lport = adhocSockets[idx]->data.ptp.lport;
	internal->data.ptp.paddr = mac_cpy;
	internal->data.ptp.pport = reverse_port_simple(port_cpy);
	ptpSetEstablished(internal);
	internal->data.ptp.rcv_sb_cc = adhocSockets[idx]->data.ptp.rcv_sb_cc;
	internal->data.ptp.snd_sb_cc = adhocSockets[idx]->data.ptp.snd_sb_cc;
	internal->buffer_size = adhocSockets[idx]->buffer_size;
	internal->ptpNoSendBuffer = adhocSockets[idx]->ptpNoSendBuffer;
	internal->flags = 0;
	internal->connectThread = NULL;

	AdhocSocket **slot = NULL;
	int i;
	i = FindFreeAdhocSocketSlot();
	if (i < MAX_SOCKET) {
		slot = &adhocSockets[i];
	}

	if (slot == NULL) {
		ptp_close(new_ptp_socket);
		free(internal);
		ERROR_LOG(Log::sceNet, "%s: critical: cannot find an empty mapper slot", __func__);
		return SCE_NET_ADHOC_ERROR_WOULD_BLOCK;
	}

	// Its own, not the listener's: blocking calls are told apart by it.
	internal->data.ptp.id = AEMU_POSTOFFICE_ID_BASE + i;
	*slot = internal;

	if (saddr != NULL) {
		*saddr = mac_cpy;
	}
	if (sport != NULL) {
		*sport = reverse_port_simple(port_cpy);
	}

	ERROR_LOG(Log::sceNet, "RelayDiag: PTP accept consumed id=%d lport=%u peer=%s:%u handle=%p backlogLeft=%zu", i + 1, internal->data.ptp.lport, mac2str(&mac_cpy).c_str(), reverse_port_simple(port_cpy), internal->postofficeHandle, backlog.pending.size());
	INFO_LOG(Log::sceNet, "%s: accepted ptp socket with id %d %p", __func__, i + 1, internal->postofficeHandle);
	return i + 1;
}

int RelayTransport::DoBlockingPtpAccept(AdhocSocketRequest &req, s64 &result) {
	int ret = ptp_accept_postoffice(req.id - 1, req.remoteMAC, req.remotePort);
	if (ret >= 0) {
		result = ret;
		return 0;
	}

	// SCE_NET_ADHOC_ERROR_WOULD_BLOCK
	u64 now = CoreTiming::GetGlobalTimeUs();
	if (req.timeout == 0 || now - req.startTime <= req.timeout) {
		return -1;
	}
	AdhocSocket *listener = adhocSockets[req.id - 1];
	ERROR_LOG(Log::sceNet, "RelayDiag: blocking PTP accept timed out id=%d lport=%u elapsed=%llu timeout=%u handle=%p inGroup=%d", req.id, listener ? listener->data.ptp.lport : 0, (unsigned long long)(now - req.startTime), req.timeout, listener ? listener->postofficeHandle : nullptr, NetAdhocctl_InServerGroup() ? 1 : 0);
	result = SCE_NET_ADHOC_ERROR_TIMEOUT;
	DEBUG_LOG(Log::sceNet, "sceNetAdhocPtpAccept[%i]: Socket Error (%i)", req.id, EAGAIN);
	return 0;
}

static int ptp_connect_postoffice(int idx, const char *caller) {
	AdhocSocket *internal = adhocSockets[idx];
	if (relayDisabled) {
		ERROR_LOG(Log::sceNet, "RelayDiag: PTP connect refused because relay is disabled id=%d lport=%u pport=%u peer=%s", idx + 1, internal->data.ptp.lport, internal->data.ptp.pport, mac2str(&internal->data.ptp.paddr).c_str());
		return SCE_NET_ADHOC_ERROR_CONNECTION_REFUSED;
	}

	struct aemu_postoffice_sock_addr addr;
	auto server_ip = GetAdhocServerIP();
	addr.addr = server_ip.in.sin_addr.s_addr;
	addr.port = htons(AEMU_POSTOFFICE_PORT);

	if (takeRelayConnectedHandle(internal)) {
		return 0;
	}

	auto existing = relayConnects.find(internal);
	if (existing != relayConnects.end()) {
		bool done;
		{
			std::lock_guard<std::mutex> lock(existing->second->mutex);
			done = existing->second->done;
		}
		if (!done) {
			DEBUG_LOG(Log::sceNet, "%s: id %d is connecting", __func__, idx + 1);
			return SCE_NET_ADHOC_ERROR_WOULD_BLOCK;
		}
		// The previous attempt finished without a connection; a new one replaces it.
		relayConnects.erase(existing);
	}

	std::shared_ptr<RelayConnectState> state = std::make_shared<RelayConnectState>();
	relayConnects[internal] = state;
	{
		std::lock_guard<std::mutex> lock(relayConnectWorkerMutex);
		relayConnectWorkerCount++;
	}

	SceNetEtherAddr laddr = internal->data.ptp.laddr;
	SceNetEtherAddr daddr = internal->data.ptp.paddr;
	fixGameMac(&daddr);
	int lport = offset_port_simple(internal->data.ptp.lport);
	int dport = offset_port_simple(internal->data.ptp.pport);
	ERROR_LOG(Log::sceNet, "RelayDiag: starting PTP connect worker id=%d caller=%s local=%s lport=%d(off %d) peer=%s dport=%d(off %d) udp=%d", idx + 1, caller, mac2str(&laddr).c_str(), (int)internal->data.ptp.lport, lport, mac2str(&daddr).c_str(), (int)internal->data.ptp.pport, dport, netAdhocUseUdp ? 1 : 0);
	std::thread connectThread([state, addr, laddr, daddr, lport, dport, idx, caller] {
		int connect_state = 0;
		void *ptp_socket = ptp_connect_v4(&addr, (const char *)&laddr, lport, (const char *)&daddr, dport, netAdhocUseUdp, true, relayConnectAborted, state.get(), &connect_state);
		if (ptp_socket != NULL) {
			bool abandoned = false;
			{
				std::lock_guard<std::mutex> lock(state->mutex);
				if (state->abandoned) {
					abandoned = true;
				} else {
					state->handle = ptp_socket;
					state->result = 0;
					state->done = true;
				}
			}
			if (abandoned) {
				ERROR_LOG(Log::sceNet, "RelayDiag: PTP connect worker closing abandoned handle id=%d handle=%p", idx + 1, ptp_socket);
				INFO_LOG(Log::sceNet, "Relay: closing handle of abandoned ptp connect on id %d", idx + 1);
				ptp_close(ptp_socket);
			} else {
				ERROR_LOG(Log::sceNet, "RelayDiag: PTP connect worker succeeded id=%d caller=%s handle=%p peer=%s lport=%d dport=%d", idx + 1, caller, ptp_socket, mac2str(&daddr).c_str(), lport, dport);
				// ptp connect result is not used for checking if relay is working
				INFO_LOG(Log::sceNet, "%s: connected ptp socket with id %d %p", caller, idx + 1, ptp_socket);
			}
		} else {
			bool abandoned = false;
			{
				std::lock_guard<std::mutex> lock(state->mutex);
				if (!state->abandoned) {
					state->result = SCE_NET_ADHOC_ERROR_CONNECTION_REFUSED;
					state->done = true;
				} else {
					abandoned = true;
				}
			}
			if (!abandoned) {
				ERROR_LOG(Log::sceNet, "RelayDiag: PTP connect worker failed id=%d caller=%s connect_state=%d peer=%s lport=%d dport=%d", idx + 1, caller, connect_state, mac2str(&daddr).c_str(), lport, dport);
			}
			// do not count ptp connect failure as relay failure, since it could be the other client not accepting the connection
			ERROR_LOG(Log::sceNet, "%s: failed connecting to ptp socket, %d", caller, connect_state);
		}
		relayConnectWorkerFinished();
	});
	connectThread.detach();

	DEBUG_LOG(Log::sceNet, "%s: started connect thread on id %d", __func__, idx + 1);
	return SCE_NET_ADHOC_ERROR_WOULD_BLOCK;
}

bool RelayTransport::PtpConnectionUp(AdhocSocket *sock) {
	return takeRelayConnectedHandle(sock);
}

int RelayTransport::PtpConnect(int id, const sockaddr_in &sin, int *error) {
	// A PSP refuses a connect to itself at once when nothing listens on the port (pspautotests
	// net/adhoc/ptp), where the relay would take seconds to give up. NBA 2K13's joiner tries itself first.
	AdhocSocket *sock = adhocSockets[id - 1];
	if (takeRelayConnectedHandle(sock)) {
		return 0;
	}
	if (isLocalMac(&sock->data.ptp.paddr) && !isPTPPortInUse(sock->data.ptp.pport, true)) {
		ERROR_LOG(Log::sceNet, "RelayDiag: PTP connect to self refused id=%d lport=%u pport=%u peer=%s", id, sock->data.ptp.lport, sock->data.ptp.pport, mac2str(&sock->data.ptp.paddr).c_str());
		*error = ECONNREFUSED;
		return SOCKET_ERROR;
	}
	if (ptp_connect_postoffice(id - 1, __func__) != 0) {
		*error = EAGAIN;
		return SOCKET_ERROR;
	}
	return 0;
}

int RelayTransport::PtpConnectPoll(AdhocSocket *sock, int *error) {
	if (takeRelayConnectedHandle(sock)) {
		// the handle is there, we're ready to go
		*error = 0;
		return 1;
	}
	bool done = false;
	int result = 0;
	auto it = relayConnects.find(sock);
	if (it != relayConnects.end()) {
		std::lock_guard<std::mutex> lock(it->second->mutex);
		done = it->second->done;
		result = it->second->result;
	}
	if (done && result == SCE_NET_ADHOC_ERROR_CONNECTION_REFUSED) {
		*error = ECONNREFUSED;
	} else {
		*error = EAGAIN;
	}
	return SOCKET_ERROR;
}

static int pdp_create_postoffice(const SceNetEtherAddr *saddr, int sport, int bufsize, bool enet_reliable) {
	if (relayDisabled) {
		return hleLogDebug(Log::sceNet, ERROR_NET_NO_SPACE, "relay disabled");
	}

	AdhocSocket *internal = (AdhocSocket*)malloc(sizeof(AdhocSocket));
	if (internal == NULL) {
		return hleLogDebug(Log::sceNet, ERROR_NET_NO_SPACE, "net no space");
	}
	memset(internal, 0, sizeof(AdhocSocket));

	internal->type = SOCK_PDP;
	internal->postofficeHandle = NULL;
	internal->data.pdp.laddr = *saddr;
	internal->data.pdp.lport = sport;
	internal->data.pdp.rcv_sb_cc = 0;
	internal->buffer_size = bufsize;
	internal->flags = 0;
	internal->lastAttempt = 0;
	internal->internalLastAttempt = 0;
	internal->postofficePdpEnetReliable = enet_reliable;

	AdhocSocket **free_slot = NULL;
	int i;
	i = FindFreeAdhocSocketSlot();
	if (i < MAX_SOCKET) {
		free_slot = &adhocSockets[i];
	}
	if (free_slot == NULL) {
		free(internal);
		return ERROR_NET_NO_SPACE;
	}

	internal->data.pdp.id = AEMU_POSTOFFICE_ID_BASE + i;

	*free_slot = internal;
	pdp_postoffice_recover(i);
	INFO_LOG(Log::sceNet, "%s: created pdp socket with id %d %p", __func__, i + 1, internal->postofficeHandle);
	return i + 1;
}

int RelayTransport::PdpCreate(const SceNetEtherAddr *saddr, int port, int bufferSize, u32 flag, bool isClient, bool enetReliable) {
	return pdp_create_postoffice(saddr, port, bufferSize, enetReliable);
}

static bool postoffice_can_recv_or_listen_has_request(int idx) {
	AdhocSocket *internal = adhocSockets[idx];
	if (internal->type == SOCK_PTP) {
		if (internal->data.ptp.state == ADHOC_PTP_STATE_LISTEN) {
			fillRelayBacklog(idx);
			return !relayBacklogs[internal].pending.empty();
		} else if (internal->data.ptp.state == ADHOC_PTP_STATE_ESTABLISHED) {
			void *ptp_handle = internal->postofficeHandle;
			if (ptp_handle == NULL) {
				return false;
			}
			// A closed connection reads as readable, so the poll looks at PtpPeerClosed.
			if (fillRelayPtpQueue(internal) == AEMU_POSTOFFICE_CLIENT_SESSION_DEAD) {
				return true;
			}
			if (relayPtpReadable(relayPtpQueues[internal]) > 0) {
				return true;
			}
		}
	} else {
		void *pdp_handle = pdp_postoffice_recover(idx);
		if (pdp_handle == NULL) {
			return false;
		}
		int peek_len = pdp_peek_next_size(pdp_handle);
		if (peek_len == AEMU_POSTOFFICE_CLIENT_SESSION_DEAD) {
			internal->postofficeHandle = NULL;
			pdp_delete(pdp_handle);
			return false;
		}
		if (peek_len == AEMU_POSTOFFICE_CLIENT_SESSION_WOULD_BLOCK) {
			return false;
		}
		if (peek_len >= 0) {
			return true;
		}
	}
	return false;
}

static bool postoffice_can_send(int idx) {
	AdhocSocket *internal = adhocSockets[idx];
	if (internal->type == SOCK_PTP) {
		// A listener's or unconnected socket's handle isn't a PDP session (pspautotests net/adhoc/pair/ptppoll).
		if (internal->data.ptp.state != ADHOC_PTP_STATE_ESTABLISHED) {
			return false;
		}
		void *ptp_handle = internal->postofficeHandle;
		if (ptp_handle == NULL) {
			return false;
		}
		if (ptp_is_dead(ptp_handle)) {
			return false;
		}
		return ptp_send_buf_not_full(ptp_handle);
	} else {
		void *pdp_handle = pdp_postoffice_recover(idx);
		if (pdp_handle == NULL) {
			return false;
		}
		if (pdp_is_dead(pdp_handle)) {
			internal->postofficeHandle = NULL;
			pdp_delete(pdp_handle);
			return false;
		}
		return pdp_send_buf_not_full(pdp_handle);
	}
	return false;
}

int RelayTransport::PollWait(SceNetAdhocPollSd *sds, int count, int timeout, AdhocPollState *states) {
	for (int i = 0; i < count; i++) {
		if (sds[i].id > 0 && sds[i].id <= MAX_SOCKET && adhocSockets[sds[i].id - 1] != NULL) {
			states[i].readable = postoffice_can_recv_or_listen_has_request(sds[i].id - 1);
			states[i].writable = (sds[i].events & ADHOC_EV_SEND) && postoffice_can_send(sds[i].id - 1);
		}
	}
	return 0;
}

static int pdp_delete_postoffice(int idx) {
	AdhocSocket *internal = adhocSockets[idx];
	if (internal->postofficeHandle != NULL) {
		pdp_delete(internal->postofficeHandle);
	}
	adhocSockets[idx] = NULL;
	free(internal);
	INFO_LOG(Log::sceNet, "%s: closed pdp socket with id %d", __func__, idx + 1);
	return 0;
}

int RelayTransport::PdpDelete(int id) {
	return pdp_delete_postoffice(id - 1);
}

void RelayTransport::PtpUpdateRecvStat(AdhocSocket *sock) {
	// A listener's handle is a listen session, which has no data.
	int waiting = 0;
	if (sock->postofficeHandle != NULL && sock->data.ptp.state != ADHOC_PTP_STATE_LISTEN) {
		fillRelayPtpQueue(sock);
		RelayPtpQueue &queue = relayPtpQueues[sock];
		queue.statCalls++;
		waiting = (int)relayPtpReadable(queue);
	}
	sock->data.ptp.rcv_sb_cc = std::max(0, waiting);
}

static int ptp_open_postoffice(const SceNetEtherAddr *saddr, uint16_t sport, const SceNetEtherAddr *daddr, uint16_t dport, uint32_t bufsize, uint32_t rexmt_int, int rexmt_cnt) {
	AdhocSocket *internal = (AdhocSocket *)malloc(sizeof(AdhocSocket));
	if (internal == NULL) {
		ERROR_LOG(Log::sceNet, "%s: ran out of heap memory trying to open ptp socket", __func__);
		return ERROR_NET_NO_SPACE;
	}
	memset(internal, 0, sizeof(AdhocSocket));
	internal->retry_interval = rexmt_int;
	internal->retry_count = rexmt_cnt;

	internal->type = SOCK_PTP;
	internal->postofficeHandle = NULL;
	internal->data.ptp.state = ADHOC_PTP_STATE_CLOSED;
	internal->data.ptp.laddr = *saddr;
	internal->data.ptp.lport = sport == 0 ? get_random_unused_ptp_port() : sport;
	internal->data.ptp.paddr = *daddr;
	internal->data.ptp.pport = dport;
	internal->data.ptp.rcv_sb_cc = bufsize;
	internal->buffer_size = bufsize;
	internal->data.ptp.snd_sb_cc = 0;
	internal->flags = 0;
	internal->connectThread = NULL;
	internal->connectThreadDone = true;
	internal->lastAttempt = 0;
	internal->internalLastAttempt = 0;

	AdhocSocket **slot = NULL;
	int i;
	i = FindFreeAdhocSocketSlot();
	if (i < MAX_SOCKET) {
		slot = &adhocSockets[i];
	}

	if (slot == NULL) {
		free(internal);
		ERROR_LOG(Log::sceNet, "%s: cannot find free socket mapper slot while opening ptp socket", __func__);
		return ERROR_NET_NO_SPACE;
	}

	internal->data.ptp.id = AEMU_POSTOFFICE_ID_BASE + i;

	*slot = internal;
	INFO_LOG(Log::sceNet, "%s: created ptp socket with id %d", __func__, i + 1);

	// PtpOpen starts connecting by itself: on the PSP the client is ESTABLISHED right after it (pspautotests
	// net/adhoc/ptp). The Warriors sends without calling PtpConnect.
	NetAdhocPtp_Connect(i + 1, 0, 1, false);

	return i + 1;
}

int RelayTransport::PtpOpen(const SceNetEtherAddr *saddr, int sport, const SceNetEtherAddr *daddr, int dport, int bufsize, int rexmt_int, int rexmt_cnt, int flag) {
	int id = ptp_open_postoffice(saddr, sport, daddr, dport, bufsize, rexmt_int, rexmt_cnt);
	if (id > 0) {
		AdhocSocket *sock = adhocSockets[id - 1];
		ERROR_LOG(Log::sceNet, "RelayDiag: PTP open id=%d lport=%u pport=%u peer=%s buf=%d rexmt=%d/%d flag=%d inGroup=%d", id, sock->data.ptp.lport, sock->data.ptp.pport, mac2str(&sock->data.ptp.paddr).c_str(), bufsize, rexmt_int, rexmt_cnt, flag, NetAdhocctl_InServerGroup() ? 1 : 0);
	} else {
		ERROR_LOG(Log::sceNet, "RelayDiag: PTP open failed lport=%d pport=%d peer=%s result=%d relayDisabled=%d", sport, dport, mac2str(daddr).c_str(), id, relayDisabled ? 1 : 0);
	}
	return id;
}

int RelayTransport::PtpAccept(int id, SceNetEtherAddr *addr, uint16_t *port, int timeout, int flag) {
	int newsocket = ptp_accept_postoffice(id - 1, addr, port);
	if (newsocket >= 0) {
		return newsocket;
	}

	// SCE_NET_ADHOC_ERROR_WOULD_BLOCK
	if (flag == 0) {
		// Simulate blocking behaviour with non-blocking socket
		u64 threadSocketId = ((u64)__KernelGetCurThread()) << 32 | adhocSockets[id - 1]->data.ptp.id;
		return WaitBlockingAdhocSocket(threadSocketId, PTP_ACCEPT, id, nullptr, nullptr, timeout, addr, port, "ptp accept");
	}
	// Prevent spamming Debug Log with retries of non-bocking socket
	VERBOSE_LOG(Log::sceNet, "sceNetAdhocPtpAccept[%i]: Socket Error (%i)", id, EAGAIN);
	return hleLogVerbose(Log::sceNet, SCE_NET_ADHOC_ERROR_WOULD_BLOCK, "would block");
}

static int ptp_close_postoffice(int idx) {
	AdhocSocket *internal = adhocSockets[idx];
	ERROR_LOG(Log::sceNet, "RelayDiag: ptp_close_postoffice id=%d lport=%u pport=%u peer=%s state=%d handle=%p", idx + 1, internal->data.ptp.lport, internal->data.ptp.pport, mac2str(&internal->data.ptp.paddr).c_str(), internal->data.ptp.state, internal->postofficeHandle);

	abandonRelayConnect(internal);

	void *socket = internal->postofficeHandle;
	if (socket != NULL) {
		if (internal->data.ptp.state == ADHOC_PTP_STATE_LISTEN) {
			ptp_listen_close(socket);
		} else {
			ptp_close(socket);
		}
	}
	closeRelayBacklog(internal);
	closeRelayPtpQueue(internal);
	adhocSockets[idx] = NULL;
	free(internal);
	INFO_LOG(Log::sceNet, "%s: closed ptp socket with id %d", __func__, idx + 1);
	return 0;
}

int RelayTransport::PtpClose(int id) {
	return ptp_close_postoffice(id - 1);
}

static int ptp_listen_postoffice(const SceNetEtherAddr *saddr, uint16_t sport, uint32_t bufsize, uint32_t rexmt_int, int rexmt_cnt) {
	if (relayDisabled) {
		return ERROR_NET_NO_SPACE;
	}

	// server connect delegated to accept
	AdhocSocket *internal = (AdhocSocket *)malloc(sizeof(AdhocSocket));
	if (internal == NULL) {
		ERROR_LOG(Log::sceNet, "%s: out of heap memory when creating ptp listen socket", __func__);
		return ERROR_NET_NO_SPACE;
	}
	memset(internal, 0, sizeof(AdhocSocket));
	internal->retry_interval = rexmt_int;
	internal->retry_count = rexmt_cnt;

	internal->postofficeHandle = NULL;
	internal->type = SOCK_PTP;
	internal->data.ptp.laddr = *saddr;
	internal->data.ptp.lport = sport;
	internal->data.ptp.state = ADHOC_PTP_STATE_LISTEN;
	internal->data.ptp.rcv_sb_cc = bufsize;
	internal->buffer_size = bufsize;
	internal->data.ptp.snd_sb_cc = 0;
	internal->flags = 0;
	internal->connectThread = NULL;
	internal->lastAttempt = 0;
	internal->internalLastAttempt = 0;

	AdhocSocket **slot = NULL;
	int i;
	i = FindFreeAdhocSocketSlot();
	if (i < MAX_SOCKET) {
		slot = &adhocSockets[i];
	}

	if (slot == NULL) {
		ERROR_LOG(Log::sceNet, "%s: out of socket slots when creating adhoc ptp listen socket", __func__);
		free(internal);
		return ERROR_NET_NO_SPACE;
	}

	internal->data.ptp.id = AEMU_POSTOFFICE_ID_BASE + i;

	*slot = internal;
	ptp_listen_postoffice_recover(i);
	INFO_LOG(Log::sceNet, "%s: created ptp listen socket with id %d %p", __func__, i + 1, internal->postofficeHandle);
	return i + 1;
}

int RelayTransport::PtpListen(const SceNetEtherAddr *saddr, int sport, int bufsize, int rexmt_int, int rexmt_cnt, int backlog, bool isClient, int flag) {
	int id = ptp_listen_postoffice(saddr, sport, bufsize, rexmt_int, rexmt_cnt);
	if (id > 0) {
		RelayBacklog &b = relayBacklogs[adhocSockets[id - 1]];
		b.size = std::max(1, backlog);
		ERROR_LOG(Log::sceNet, "RelayDiag: PTP listen id=%d lport=%u backlog=%d handle=%p buf=%d rexmt=%d/%d flag=%d inGroup=%d", id, adhocSockets[id - 1]->data.ptp.lport, b.size, adhocSockets[id - 1]->postofficeHandle, bufsize, rexmt_int, rexmt_cnt, flag, NetAdhocctl_InServerGroup() ? 1 : 0);
	} else {
		ERROR_LOG(Log::sceNet, "RelayDiag: PTP listen failed lport=%d result=%d relayDisabled=%d inGroup=%d", sport, id, relayDisabled ? 1 : 0, NetAdhocctl_InServerGroup() ? 1 : 0);
	}
	return id;
}

int RelayTransport::PtpSend(int id, const char *data, int *len, int timeout, int flag) {
	auto& ptpsocket = adhocSockets[id - 1]->data.ptp;
	int sent = ptp_send_postoffice(id - 1, data, len);
	if (sent == 0) {
		hleEatMicro(AdhocPtpSendUs(*len));
		return 0;
	}
	if (sent == SOCKET_ERROR) {
		ERROR_LOG(Log::sceNet, "RelayDiag: PtpSend id=%d lport=%u pport=%u peer=%s state=%d len=%d -> DISCONNECTED", id, ptpsocket.lport, ptpsocket.pport, mac2str(&ptpsocket.paddr).c_str(), ptpsocket.state, *len);
		ptpsocket.state = ADHOC_PTP_STATE_CLOSED;
		return SCE_NET_ADHOC_ERROR_DISCONNECTED;
	}

	// SCE_NET_ADHOC_ERROR_WOULD_BLOCK
	if (flag)
		return hleLogVerbose(Log::sceNet, SCE_NET_ADHOC_ERROR_WOULD_BLOCK, "would block");

	// Simulate blocking behaviour with non-blocking socket
	u64 threadSocketId = ((u64)__KernelGetCurThread()) << 32 | ptpsocket.id;
	return WaitBlockingAdhocSocket(threadSocketId, PTP_SEND, id, (void*)data, len, timeout, nullptr, nullptr, "ptp send");
}

int RelayTransport::PtpRecv(int id, void *buf, int *len, int timeout, int flag) {
	auto& ptpsocket = adhocSockets[id - 1]->data.ptp;
	int received = ptp_recv_postoffice(id - 1, buf, len);
	if (received == 0) {
		// we got data
		DEBUG_LOG(Log::sceNet, "sceNetAdhocPtpRecv[%i:%u]: Result:%i (Error:%i)", id, ptpsocket.lport, received, 0);
		hleEatMicro(AdhocPtpRecvUs(*len));
		return 0;
	}
	if (received == SOCKET_ERROR) {
		// the socket died, let the game know
		ERROR_LOG(Log::sceNet, "RelayDiag: PtpRecv id=%d lport=%u pport=%u peer=%s state=%d len=%d -> DISCONNECTED", id, ptpsocket.lport, ptpsocket.pport, mac2str(&ptpsocket.paddr).c_str(), ptpsocket.state, *len);
		ptpsocket.state = ADHOC_PTP_STATE_CLOSED;
		DEBUG_LOG(Log::sceNet, "sceNetAdhocPtpRecv[%i:%u]: Result:%i (Error:%i)", id, ptpsocket.lport, received, 0);
		return SCE_NET_ADHOC_ERROR_DISCONNECTED;
	}

	// SCE_NET_ADHOC_ERROR_WOULD_BLOCK
	if (flag == 0) {
		// Simulate blocking behaviour with non-blocking socket
		u64 threadSocketId = ((u64)__KernelGetCurThread()) << 32 | ptpsocket.id;
		return WaitBlockingAdhocSocket(threadSocketId, PTP_RECV, id, buf, len, timeout, nullptr, nullptr, "ptp recv");
	}

	return hleLogVerbose(Log::sceNet, SCE_NET_ADHOC_ERROR_WOULD_BLOCK, "would block");
}

int RelayTransport::PtpFlush(int socketId) {
	// there's no manual flushing in the relay library, it's by default no delay there
	return 0;
}
