/*
 * Copyright 2026, Kris Beazley (ablyss) hrecord@epluribusunix.net
 * All rights reserved. Distributed under the terms of the MIT license.
 *
 * The mix's place in PipeWire (see mix_bus.h).
 *
 * Two streams: "hrecord_mix", which presents itself as an output (media.class Audio/Sink), and "hrecord_mix_out", which plays
 * the processed sound and follows the default output like any program. The default output itself is not changed, so the volume
 * keys still set the volume of the speakers, after the mix.
 *
 * A program is taken over when it is linked to the default output:
 *   - a playback stream that the session manager links (autoconnect) is given "hrecord_mix" as its target, in the "default"
 *     metadata, and the session manager moves it;
 *   - a program that makes its own links (the Media Kit's units and graphs, --target 0) has them made again to hrecord_mix.
 * Stop() undoes both. If hrecord is killed, the targets fall back to the default output by themselves; links that were made
 * again are lost with hrecord, and such a program has to connect again.
 */

#include "mix_bus.h"

#include <pipewire/pipewire.h>
#include <pipewire/extensions/metadata.h>
#include <spa/param/audio/format-utils.h>

#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <string>
#include <vector>

namespace MixBus {
namespace {

const int kRate = 48000;
const int kChannels = 2;
const int kStride = kChannels * sizeof(float);

// One writer, one reader, no locks. Frames are stereo floats.
class Ring {
public:
	static const size_t kFrames = 1 << 15;		// 680 ms

	void Reset() { fHead = 0; fTail = 0; }
	size_t Fill() const { return fHead.load(std::memory_order_acquire) - fTail.load(std::memory_order_acquire); }

	// What does not fit is left out.
	void Write(const float* from, size_t frames)
	{
		size_t head = fHead.load(std::memory_order_relaxed);
		frames = std::min(frames, kFrames - (head - fTail.load(std::memory_order_acquire)));
		for (size_t i = 0; i < frames; i++, head++) {
			fData[(head % kFrames) * 2] = from[2 * i];
			fData[(head % kFrames) * 2 + 1] = from[2 * i + 1];
		}
		fHead.store(head, std::memory_order_release);
	}

	size_t Read(float* into, size_t frames)
	{
		size_t tail = fTail.load(std::memory_order_relaxed);
		frames = std::min(frames, fHead.load(std::memory_order_acquire) - tail);
		for (size_t i = 0; i < frames; i++, tail++) {
			into[2 * i] = fData[(tail % kFrames) * 2];
			into[2 * i + 1] = fData[(tail % kFrames) * 2 + 1];
		}
		fTail.store(tail, std::memory_order_release);
		return frames;
	}

	void Skip(size_t frames)
	{
		fTail.store(fTail.load(std::memory_order_relaxed) + std::min(frames, Fill()), std::memory_order_release);
	}

private:
	float fData[kFrames * 2];
	std::atomic<size_t> fHead{0}, fTail{0};
};

struct Node {
	std::string name, mediaClass, serial;
	bool known = false;			// its own properties have arrived
	bool autoconnect = true;
	pw_proxy* proxy = nullptr;
	spa_hook listener;
};

struct Port {
	uint32_t node;
	bool input, monitor;
	std::string channel;
};

struct Link {
	uint32_t outNode, outPort, inNode, inPort;
	bool dropped = false;		// asked to be removed
};

// A link of a program's own that was made again to the mix.
struct Moved {
	uint32_t outNode, outPort;
	std::string channel;
	pw_proxy* proxy;
};

pw_thread_loop* gLoop = nullptr;
pw_context* gContext = nullptr;
pw_core* gCore = nullptr;
pw_registry* gRegistry = nullptr;
pw_metadata* gMetadata = nullptr;
pw_stream* gSink = nullptr;
pw_stream* gPlayback = nullptr;
spa_source* gEvaluate = nullptr;
spa_hook gRegistryListener, gMetadataListener, gCoreListener, gSinkListener, gPlaybackListener;

std::map<uint32_t, Node*> gNodes;
std::map<uint32_t, Port> gPorts;
std::map<uint32_t, Link> gLinks;
std::map<uint32_t, bool> gTargeted;		// streams given the mix as their target
std::vector<Moved> gMoved;
std::string gDefaultSink;				// the node name of the default output
int gSyncSeq = 0;

ProcessFunc gProcess = nullptr;
Ring gPlayRing, gRecordRing;
sem_t gRecordReady;
std::atomic<bool> gRunning(false);

void Changed()
{
	if (gEvaluate != nullptr)
		pw_loop_signal_event(pw_thread_loop_get_loop(gLoop), gEvaluate);
}

// ---- the sound (PipeWire's data thread) ----

void SinkProcess(void*)
{
	pw_buffer* buffer = pw_stream_dequeue_buffer(gSink);
	if (buffer == nullptr)
		return;
	spa_data& d = buffer->buffer->datas[0];
	if (d.data != nullptr) {
		const size_t offset = std::min(d.chunk->offset, d.maxsize);
		int frames = std::min(d.chunk->size, d.maxsize - (uint32_t)offset) / kStride;
		const float* from = (const float*)((const char*)d.data + offset);
		while (frames > 0) {
			float block[1024 * 2];
			const int n = std::min(frames, 1024);
			memcpy(block, from, (size_t)n * kStride);
			gProcess(block, n);
			gPlayRing.Write(block, n);
			gRecordRing.Write(block, n);
			from += n * 2;
			frames -= n;
		}
		sem_post(&gRecordReady);
	}
	pw_stream_queue_buffer(gSink, buffer);
}

void PlaybackProcess(void*)
{
	pw_buffer* buffer = pw_stream_dequeue_buffer(gPlayback);
	if (buffer == nullptr)
		return;
	spa_data& d = buffer->buffer->datas[0];
	if (d.data != nullptr) {
		size_t frames = d.maxsize / kStride;
		if (buffer->requested != 0)
			frames = std::min(frames, (size_t)buffer->requested);
		// (more than a few cycles waiting is only delay: the oldest goes)
		const size_t fill = gPlayRing.Fill();
		if (fill > frames * 3)
			gPlayRing.Skip(fill - frames);
		const size_t got = gPlayRing.Read((float*)d.data, frames);
		memset((char*)d.data + got * kStride, 0, (frames - got) * kStride);
		d.chunk->offset = 0;
		d.chunk->stride = kStride;
		d.chunk->size = frames * kStride;
	}
	pw_stream_queue_buffer(gPlayback, buffer);
}

// ---- the graph (the thread loop) ----

void NodeInfo(void* data, const pw_node_info* info)
{
	Node* node = (Node*)data;
	if (info == nullptr || info->props == nullptr)
		return;
	const char* autoconnect = spa_dict_lookup(info->props, PW_KEY_NODE_AUTOCONNECT);
	if (autoconnect != nullptr)
		node->autoconnect = strcmp(autoconnect, "false") != 0 && strcmp(autoconnect, "0") != 0;
	node->known = true;
	Changed();
}

const pw_node_events kNodeEvents = [] {
	pw_node_events e = {};
	e.version = PW_VERSION_NODE_EVENTS;
	e.info = NodeInfo;
	return e;
}();

int MetadataProperty(void*, uint32_t subject, const char* key, const char*, const char* value)
{
	if (subject != 0 || key == nullptr || strcmp(key, "default.audio.sink") != 0)
		return 0;
	gDefaultSink.clear();
	// {"name":"<node name>"}
	const char* at = value != nullptr ? strstr(value, "\"name\"") : nullptr;
	if (at != nullptr && (at = strchr(at + 6, '"')) != nullptr) {
		const char* end = strchr(at + 1, '"');
		if (end != nullptr)
			gDefaultSink.assign(at + 1, end - at - 1);
	}
	Changed();
	return 0;
}

const pw_metadata_events kMetadataEvents = [] {
	pw_metadata_events e = {};
	e.version = PW_VERSION_METADATA_EVENTS;
	e.property = MetadataProperty;
	return e;
}();

uint32_t Number(const spa_dict* props, const char* key)
{
	const char* value = spa_dict_lookup(props, key);
	return value != nullptr ? (uint32_t)strtoul(value, nullptr, 10) : SPA_ID_INVALID;
}

std::string Text(const spa_dict* props, const char* key)
{
	const char* value = spa_dict_lookup(props, key);
	return value != nullptr ? value : "";
}

void Global(void*, uint32_t id, uint32_t, const char* type, uint32_t, const spa_dict* props)
{
	if (props == nullptr)
		return;
	if (strcmp(type, PW_TYPE_INTERFACE_Node) == 0) {
		Node* node = new Node();
		node->name = Text(props, PW_KEY_NODE_NAME);
		node->mediaClass = Text(props, PW_KEY_MEDIA_CLASS);
		node->serial = Text(props, PW_KEY_OBJECT_SERIAL);
		node->proxy = (pw_proxy*)pw_registry_bind(gRegistry, id, type, PW_VERSION_NODE, 0);
		if (node->proxy != nullptr)
			pw_node_add_listener((pw_node*)node->proxy, &node->listener, &kNodeEvents, node);
		gNodes[id] = node;
	} else if (strcmp(type, PW_TYPE_INTERFACE_Port) == 0) {
		Port port;
		port.node = Number(props, PW_KEY_NODE_ID);
		port.input = Text(props, PW_KEY_PORT_DIRECTION) == "in";
		port.monitor = Text(props, PW_KEY_PORT_MONITOR) == "true";
		port.channel = Text(props, PW_KEY_AUDIO_CHANNEL);
		gPorts[id] = port;
	} else if (strcmp(type, PW_TYPE_INTERFACE_Link) == 0) {
		Link link;
		link.outNode = Number(props, PW_KEY_LINK_OUTPUT_NODE);
		link.outPort = Number(props, PW_KEY_LINK_OUTPUT_PORT);
		link.inNode = Number(props, PW_KEY_LINK_INPUT_NODE);
		link.inPort = Number(props, PW_KEY_LINK_INPUT_PORT);
		gLinks[id] = link;
	} else if (strcmp(type, PW_TYPE_INTERFACE_Metadata) == 0 && gMetadata == nullptr
			&& Text(props, "metadata.name") == "default") {
		gMetadata = (pw_metadata*)pw_registry_bind(gRegistry, id, type, PW_VERSION_METADATA, 0);
		pw_metadata_add_listener(gMetadata, &gMetadataListener, &kMetadataEvents, nullptr);
	} else
		return;
	Changed();
}

void DropNode(Node* node)
{
	if (node->proxy != nullptr) {
		spa_hook_remove(&node->listener);
		pw_proxy_destroy(node->proxy);
	}
	delete node;
}

void GlobalRemove(void*, uint32_t id)
{
	auto node = gNodes.find(id);
	if (node != gNodes.end()) {
		DropNode(node->second);
		gNodes.erase(node);
		gTargeted.erase(id);
	}
	gPorts.erase(id);
	gLinks.erase(id);
	for (size_t i = 0; i < gMoved.size();) {
		if (gMoved[i].outPort == id || gMoved[i].outNode == id) {
			pw_proxy_destroy(gMoved[i].proxy);
			gMoved.erase(gMoved.begin() + i);
		} else
			i++;
	}
	Changed();
}

const pw_registry_events kRegistryEvents = [] {
	pw_registry_events e = {};
	e.version = PW_VERSION_REGISTRY_EVENTS;
	e.global = Global;
	e.global_remove = GlobalRemove;
	return e;
}();

// The input port of a node for this channel; SPA_ID_INVALID when it has none.
uint32_t InputPort(uint32_t node, const std::string& channel)
{
	for (const auto& port : gPorts) {
		if (port.second.node == node && port.second.input && !port.second.monitor && port.second.channel == channel)
			return port.first;
	}
	return SPA_ID_INVALID;
}

pw_proxy* MakeLink(uint32_t outNode, uint32_t outPort, uint32_t inNode, uint32_t inPort, bool linger)
{
	pw_properties* props = pw_properties_new(nullptr, nullptr);
	pw_properties_setf(props, PW_KEY_LINK_OUTPUT_NODE, "%u", outNode);
	pw_properties_setf(props, PW_KEY_LINK_OUTPUT_PORT, "%u", outPort);
	pw_properties_setf(props, PW_KEY_LINK_INPUT_NODE, "%u", inNode);
	pw_properties_setf(props, PW_KEY_LINK_INPUT_PORT, "%u", inPort);
	if (linger)
		pw_properties_set(props, PW_KEY_OBJECT_LINGER, "true");
	pw_proxy* proxy = (pw_proxy*)pw_core_create_object(gCore, "link-factory", PW_TYPE_INTERFACE_Link, PW_VERSION_LINK,
		&props->dict, 0);
	pw_properties_free(props);
	return proxy;
}

uint32_t DefaultSink()
{
	for (const auto& node : gNodes) {
		if (node.second->name == gDefaultSink && node.second->mediaClass == "Audio/Sink")
			return node.first;
	}
	return SPA_ID_INVALID;
}

// Takes over whatever plays to the default output.
void Evaluate(void*, uint64_t)
{
	if (!gRunning.load() || gMetadata == nullptr)
		return;
	const uint32_t mine = pw_stream_get_node_id(gSink), out = pw_stream_get_node_id(gPlayback);
	const uint32_t sink = DefaultSink();
	auto mix = gNodes.find(mine);
	if (sink == SPA_ID_INVALID || sink == mine || mix == gNodes.end())
		return;
	for (auto& entry : gLinks) {
		Link& link = entry.second;
		if (link.dropped || link.inNode != sink || link.outNode == mine || link.outNode == out)
			continue;
		auto source = gNodes.find(link.outNode);
		if (source == gNodes.end() || !source->second->known)
			continue;
		if (source->second->mediaClass == "Stream/Output/Audio" && source->second->autoconnect) {
			if (!gTargeted[link.outNode]) {
				gTargeted[link.outNode] = true;
				pw_metadata_set_property(gMetadata, link.outNode, "target.object", "Spa:Id",
					mix->second->serial.c_str());
			}
			continue;
		}
		auto in = gPorts.find(link.inPort);
		if (in == gPorts.end())
			continue;
		const uint32_t port = InputPort(mine, in->second.channel);
		if (port == SPA_ID_INVALID)
			continue;		// (a channel the mix has not: it stays where it is)
		pw_proxy* proxy = MakeLink(link.outNode, link.outPort, mine, port, false);
		if (proxy == nullptr)
			continue;
		gMoved.push_back({ link.outNode, link.outPort, in->second.channel, proxy });
		link.dropped = true;
		pw_registry_destroy(gRegistry, entry.first);
	}
}

void CoreDone(void*, uint32_t id, int seq)
{
	if (id == PW_ID_CORE && seq == gSyncSeq)
		pw_thread_loop_signal(gLoop, false);
}

void CoreError(void*, uint32_t id, int, int res, const char* message)
{
	// (a link that was refused, an object that was gone already: nothing to do about them)
	if (id == PW_ID_CORE && res == -EPIPE) {
		fprintf(stderr, "[-] Error: PipeWire has gone (%s).\n", message);
		gRunning = false;
		sem_post(&gRecordReady);
		pw_thread_loop_signal(gLoop, false);
	}
}

const pw_core_events kCoreEvents = [] {
	pw_core_events e = {};
	e.version = PW_VERSION_CORE_EVENTS;
	e.done = CoreDone;
	e.error = CoreError;
	return e;
}();

// Waits (with the loop locked) until PipeWire has seen everything asked so far.
void Sync()
{
	gSyncSeq = pw_core_sync(gCore, PW_ID_CORE, gSyncSeq);
	pw_thread_loop_timed_wait(gLoop, 2);
}

const pw_stream_events kSinkEvents = [] {
	pw_stream_events e = {};
	e.version = PW_VERSION_STREAM_EVENTS;
	e.process = SinkProcess;
	return e;
}();

const pw_stream_events kPlaybackEvents = [] {
	pw_stream_events e = {};
	e.version = PW_VERSION_STREAM_EVENTS;
	e.process = PlaybackProcess;
	return e;
}();

bool Connect(pw_stream* stream, pw_direction direction, int flags)
{
	uint8_t buffer[1024];
	spa_pod_builder builder = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
	spa_audio_info_raw info = {};
	info.format = SPA_AUDIO_FORMAT_F32;
	info.rate = kRate;
	info.channels = kChannels;
	info.position[0] = SPA_AUDIO_CHANNEL_FL;
	info.position[1] = SPA_AUDIO_CHANNEL_FR;
	const spa_pod* params[1] = { spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info) };
	return pw_stream_connect(stream, direction, PW_ID_ANY,
		(pw_stream_flags)(flags | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS), params, 1) >= 0;
}

void Destroy()
{
	if (gLoop != nullptr)
		pw_thread_loop_stop(gLoop);
	for (Moved& moved : gMoved)
		pw_proxy_destroy(moved.proxy);
	gMoved.clear();
	if (gPlayback != nullptr)
		pw_stream_destroy(gPlayback);
	if (gSink != nullptr)
		pw_stream_destroy(gSink);
	for (auto& node : gNodes)
		DropNode(node.second);
	gNodes.clear();
	gPorts.clear();
	gLinks.clear();
	gTargeted.clear();
	if (gMetadata != nullptr)
		pw_proxy_destroy((pw_proxy*)gMetadata);
	if (gRegistry != nullptr)
		pw_proxy_destroy((pw_proxy*)gRegistry);
	if (gCore != nullptr)
		pw_core_disconnect(gCore);
	if (gContext != nullptr)
		pw_context_destroy(gContext);
	if (gEvaluate != nullptr)
		pw_loop_destroy_source(pw_thread_loop_get_loop(gLoop), gEvaluate);
	if (gLoop != nullptr)
		pw_thread_loop_destroy(gLoop);
	gPlayback = gSink = nullptr;
	gMetadata = nullptr;
	gRegistry = nullptr;
	gCore = nullptr;
	gContext = nullptr;
	gEvaluate = nullptr;
	gLoop = nullptr;
}

}	// namespace

bool Start(ProcessFunc process)
{
	gProcess = process;
	gPlayRing.Reset();
	gRecordRing.Reset();
	sem_init(&gRecordReady, 0, 0);
	pw_init(nullptr, nullptr);

	gLoop = pw_thread_loop_new("hrecord mix", nullptr);
	if (gLoop == nullptr)
		return false;
	gContext = pw_context_new(pw_thread_loop_get_loop(gLoop), nullptr, 0);
	gCore = gContext != nullptr ? pw_context_connect(gContext, nullptr, 0) : nullptr;
	if (gCore == nullptr || pw_thread_loop_start(gLoop) < 0) {
		Destroy();
		return false;
	}

	pw_thread_loop_lock(gLoop);
	pw_core_add_listener(gCore, &gCoreListener, &kCoreEvents, nullptr);
	gEvaluate = pw_loop_add_event(pw_thread_loop_get_loop(gLoop), Evaluate, nullptr);
	gRegistry = pw_core_get_registry(gCore, PW_VERSION_REGISTRY, 0);
	pw_registry_add_listener(gRegistry, &gRegistryListener, &kRegistryEvents, nullptr);

	// (the two share a group, so that one clock drives both, and a link group, so that the session manager never plays the mix
	// into itself; their volumes are not remembered from one run to the next: the volume that counts is the output's)
	char group[64];
	snprintf(group, sizeof(group), "hrecord-mix-%d", (int)getpid());
	gSink = pw_stream_new(gCore, "hrecord Mix", pw_properties_new(
		PW_KEY_MEDIA_CLASS, "Audio/Sink",
		PW_KEY_NODE_NAME, "hrecord_mix",
		PW_KEY_NODE_DESCRIPTION, "hrecord Mix",
		PW_KEY_NODE_VIRTUAL, "true",
		PW_KEY_NODE_GROUP, group,
		PW_KEY_NODE_LINK_GROUP, group,
		PW_KEY_NODE_LATENCY, "512/48000",
		"priority.session", "0",
		"state.restore-props", "false",
		nullptr));
	gPlayback = pw_stream_new(gCore, "hrecord (mixed sound)", pw_properties_new(
		PW_KEY_MEDIA_TYPE, "Audio",
		PW_KEY_MEDIA_CATEGORY, "Playback",
		PW_KEY_MEDIA_ROLE, "Music",
		PW_KEY_NODE_NAME, "hrecord_mix_out",
		PW_KEY_NODE_DESCRIPTION, "hrecord (mixed sound)",
		PW_KEY_NODE_GROUP, group,
		PW_KEY_NODE_LINK_GROUP, group,
		PW_KEY_NODE_LATENCY, "512/48000",
		"state.restore-props", "false",
		"state.restore-target", "false",
		nullptr));
	gRunning = true;
	bool ok = gSink != nullptr && gPlayback != nullptr;
	if (ok) {
		pw_stream_add_listener(gSink, &gSinkListener, &kSinkEvents, nullptr);
		pw_stream_add_listener(gPlayback, &gPlaybackListener, &kPlaybackEvents, nullptr);
		ok = Connect(gSink, PW_DIRECTION_INPUT, 0)
			&& Connect(gPlayback, PW_DIRECTION_OUTPUT, PW_STREAM_FLAG_AUTOCONNECT);
	}
	if (ok)
		Sync();
	pw_thread_loop_unlock(gLoop);
	if (!ok || !gRunning.load()) {
		gRunning = false;
		Destroy();
		return false;
	}
	return true;
}

bool Read(float* block, int frames)
{
	size_t have = 0;
	timespec last;
	clock_gettime(CLOCK_MONOTONIC, &last);
	while (gRunning.load()) {
		have += gRecordRing.Read(block + have * 2, frames - have);
		if (have >= (size_t)frames)
			return true;
		timespec until;
		clock_gettime(CLOCK_REALTIME, &until);
		until.tv_nsec += 50 * 1000000;
		if (until.tv_nsec >= 1000000000) {
			until.tv_sec++;
			until.tv_nsec -= 1000000000;
		}
		if (sem_timedwait(&gRecordReady, &until) == 0) {
			clock_gettime(CLOCK_MONOTONIC, &last);
			continue;
		}
		// nothing for a while (no output to drive the mix): silence, as fast as sound would have come
		timespec now;
		clock_gettime(CLOCK_MONOTONIC, &now);
		const double quiet = (now.tv_sec - last.tv_sec) + (now.tv_nsec - last.tv_nsec) / 1e9;
		if (quiet >= 0.25 && quiet >= (double)frames / kRate) {
			memset(block + have * 2, 0, (frames - have) * kStride);
			return true;
		}
	}
	return false;
}

void Stop()
{
	if (gLoop == nullptr)
		return;
	pw_thread_loop_lock(gLoop);
	const bool connected = gRunning.exchange(false);
	if (connected && gMetadata != nullptr) {
		const uint32_t sink = DefaultSink();
		for (const Moved& moved : gMoved) {
			const uint32_t port = InputPort(sink, moved.channel);
			if (port != SPA_ID_INVALID)
				MakeLink(moved.outNode, moved.outPort, sink, port, true);
		}
		for (const auto& stream : gTargeted) {
			if (stream.second)
				pw_metadata_set_property(gMetadata, stream.first, "target.object", nullptr, nullptr);
		}
		Sync();
	}
	pw_thread_loop_unlock(gLoop);
	Destroy();
	sem_post(&gRecordReady);
}

}	// namespace MixBus
