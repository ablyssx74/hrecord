/*
 * Copyright 2026, Kris Beazley (ablyss) hrecord@epluribusunix.net
 * All rights reserved. Distributed under the terms of the MIT license.
 *
 * hrecord for Vitruvian: the recorder (the engine that hrecord_mixer runs).
 *
 * On Haiku hrecord takes the sound of every playing program by rewiring the Media Kit. Vitruvian has no media server: its sound
 * is PipeWire's. With --allaudio (what the mixer runs) the programs that play to the default output are moved to the mix
 * (mix_bus.cpp), so what is heard is what hrecord made of it; without it, the default output is only listened to (its monitor,
 * read through pw-cat). Either way it is the one source of the mix ("Desktop sound"). Everything after that is as on Haiku:
 * its gain, balance, mute, the mix gain, the equalizer, the limiter and the meters, the Vorbis track
 * beside the MJPEG picture in a Matroska file, and the stream to RTMP / RTSP. The command line, the --control commands and the
 * lines it prints are those of hrecord, so that the mixer window works with it.
 */

#include <Application.h>
#include "compat-vitruvian/WindowInfo.h"
#include <Bitmap.h>
#include <Screen.h>
#include <Window.h>
#include <OS.h>

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <strings.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libavutil/log.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include "eq.h"
#include "mix_bus.h"
#include "mix_limiter.h"
#include "nvenc_backend.h"
#include "stream/hrecord_stream.h"

#ifndef HRECORD_VERSION
#define HRECORD_VERSION "v0"
#endif

namespace {

const int kRate = 48000;			// the mix: stereo float at this rate
const int kChannels = 2;
const int kBlockFrames = 960;		// 20 ms

struct VideoProfile {
	const char* name;
	int fps;
	int maxDimension;	// longest edge, in pixels; 0 = record at native resolution
	int swsFlags;
	int jpegQScale;		// 1 (best) .. 31 (worst)
};

const VideoProfile kVideoProfiles[3] = {
	{ "low",    15, 1280, SWS_FAST_BILINEAR, 20 },
	{ "medium", 24, 1600, SWS_BILINEAR,      10 },
	{ "high",   30, 0,    SWS_BICUBIC,        3 },
};

inline float LinearToDb(float lin) { return lin > 0.000001f ? 20.0f * log10f(lin) : -120.0f; }
inline float DbToLinear(float db) { return powf(10.0f, db / 20.0f); }

std::atomic<bool> g_quit(false);

// ---- what the control channel sets ----
std::atomic<float> g_sourceGainDb(0.0f);
std::atomic<float> g_sourcePan(0.0f);			// -1 (left) .. +1 (right)
std::atomic<bool> g_sourceMute(false);
std::atomic<float> g_mixGainDb(0.0f);
std::atomic<float> g_ceilingDb(-1.0f);
std::atomic<float> g_releaseMs(100.0f);
std::atomic<bool> g_limiterOn(true);
std::atomic<bool> g_eqOn(false);
std::atomic<float> g_eqGain[kEqBands];
std::atomic<uint32_t> g_eqGeneration(1);
std::atomic<bool> g_showCursor(false);
std::atomic<bool> g_meter(false);
std::atomic<int> g_meterMs(1000);
bool g_control = false;
bool g_allMonitors = false;

// ---- the meters ----
inline void AtomicMax(std::atomic<float>& a, float v)
{
	float cur = a.load(std::memory_order_relaxed);
	while (v > cur && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {}
}

struct Meter {
	std::atomic<float> srcL, srcR, srcAllL, srcAllR;
	std::atomic<float> mixPreL, mixPreR, mixPostL, mixPostR, minGain;
	std::atomic<float> mixPreAll, mixPostAll, minGainAll;
	std::atomic<bool> srcActive;
	void Reset()
	{
		srcL = srcR = srcAllL = srcAllR = 0;
		mixPreL = mixPreR = mixPostL = mixPostR = mixPreAll = mixPostAll = 0;
		minGain = minGainAll = 1.0f;
		srcActive = false;
	}
};
Meter g_meterData;

// ---- the output file ----
std::mutex g_muxMutex;

struct AudioEncoder {
	AVCodecContext* codecCtx = nullptr;
	AVStream* stream = nullptr;
	SwrContext* swr = nullptr;
	AVAudioFifo* fifo = nullptr;
	AVFormatContext* fmtCtx = nullptr;
	int64_t samplesEncoded = 0;
};

std::string AvErr(int errnum)
{
	char buf[AV_ERROR_MAX_STRING_SIZE] = {0};
	av_strerror(errnum, buf, sizeof(buf));
	return std::string(buf);
}

bool SetupAudioEncoder(AVFormatContext* fmtCtx, AudioEncoder* enc)
{
	const AVCodec* codec = avcodec_find_encoder_by_name("libvorbis");
	bool nativeVorbis = false;
	if (!codec) {
		codec = avcodec_find_encoder(AV_CODEC_ID_VORBIS);
		nativeVorbis = true;
	}
	if (!codec) {
		std::cerr << "[-] Error: No Vorbis encoder is available in this FFmpeg build." << std::endl;
		return false;
	}
	AVCodecContext* codecCtx = avcodec_alloc_context3(codec);
	av_channel_layout_default(&codecCtx->ch_layout, kChannels);
	codecCtx->sample_rate = kRate;
	codecCtx->sample_fmt = AV_SAMPLE_FMT_FLTP;
	codecCtx->bit_rate = 160000;
	codecCtx->time_base = {1, kRate};
	if (nativeVorbis)
		codecCtx->strict_std_compliance = FF_COMPLIANCE_EXPERIMENTAL;
	int err = avcodec_open2(codecCtx, codec, nullptr);
	if (err < 0) {
		std::cerr << "[-] Error: Cannot open audio encoder \"" << codec->name << "\" (" << AvErr(err) << ")." << std::endl;
		avcodec_free_context(&codecCtx);
		return false;
	}
	AVStream* stream = avformat_new_stream(fmtCtx, codec);
	if (!stream || avcodec_parameters_from_context(stream->codecpar, codecCtx) < 0) {
		std::cerr << "[-] Error: Failed to create the output audio stream." << std::endl;
		avcodec_free_context(&codecCtx);
		return false;
	}
	stream->time_base = codecCtx->time_base;

	AVChannelLayout inLayout;
	av_channel_layout_default(&inLayout, kChannels);
	SwrContext* swr = nullptr;
	err = swr_alloc_set_opts2(&swr, &codecCtx->ch_layout, AV_SAMPLE_FMT_FLTP, kRate, &inLayout, AV_SAMPLE_FMT_FLT, kRate,
		0, nullptr);
	if (err >= 0 && swr)
		err = swr_init(swr);
	av_channel_layout_uninit(&inLayout);
	AVAudioFifo* fifo = av_audio_fifo_alloc(AV_SAMPLE_FMT_FLTP, kChannels, 1);
	if (err < 0 || !swr || !fifo) {
		std::cerr << "[-] Error: Failed to set up the audio resampler." << std::endl;
		avcodec_free_context(&codecCtx);
		if (swr) swr_free(&swr);
		if (fifo) av_audio_fifo_free(fifo);
		return false;
	}
	enc->codecCtx = codecCtx;
	enc->stream = stream;
	enc->swr = swr;
	enc->fifo = fifo;
	enc->fmtCtx = fmtCtx;
	enc->samplesEncoded = 0;
	return true;
}

void DrainAudioFifo(AudioEncoder* enc, bool flushShortFrame)
{
	int frameSize = enc->codecCtx->frame_size > 0 ? enc->codecCtx->frame_size : 1024;
	while (av_audio_fifo_size(enc->fifo) >= frameSize || (flushShortFrame && av_audio_fifo_size(enc->fifo) > 0)) {
		int samples = std::min(av_audio_fifo_size(enc->fifo), frameSize);
		AVFrame* frame = av_frame_alloc();
		frame->nb_samples = samples;
		frame->format = AV_SAMPLE_FMT_FLTP;
		av_channel_layout_copy(&frame->ch_layout, &enc->codecCtx->ch_layout);
		frame->sample_rate = kRate;
		av_frame_get_buffer(frame, 0);
		av_audio_fifo_read(enc->fifo, (void**)frame->data, samples);
		frame->pts = enc->samplesEncoded;
		enc->samplesEncoded += samples;
		{
			std::lock_guard<std::mutex> lock(g_muxMutex);
			if (avcodec_send_frame(enc->codecCtx, frame) == 0) {
				AVPacket* pkt = av_packet_alloc();
				while (avcodec_receive_packet(enc->codecCtx, pkt) == 0) {
					av_packet_rescale_ts(pkt, enc->codecCtx->time_base, enc->stream->time_base);
					pkt->stream_index = enc->stream->index;
					av_interleaved_write_frame(enc->fmtCtx, pkt);
					av_packet_unref(pkt);
				}
				av_packet_free(&pkt);
			}
		}
		av_frame_free(&frame);
		if (flushShortFrame)
			break;
	}
}

// Interleaved stereo float, as mixed.
void EncodeAudio(AudioEncoder* enc, const float* stereo, int frames)
{
	const uint8_t* input[1] = { (const uint8_t*)stereo };
	std::vector<float> planar((size_t)frames * kChannels + 64);
	uint8_t* output[2] = { (uint8_t*)planar.data(), (uint8_t*)(planar.data() + frames + 32) };
	int got = swr_convert(enc->swr, output, frames + 32, input, frames);
	if (got > 0) {
		av_audio_fifo_write(enc->fifo, (void**)output, got);
		DrainAudioFifo(enc, false);
	}
}

void FinishAudio(AudioEncoder* enc)
{
	if (enc->codecCtx == nullptr)
		return;
	DrainAudioFifo(enc, true);
	{
		std::lock_guard<std::mutex> lock(g_muxMutex);
		avcodec_send_frame(enc->codecCtx, nullptr);
		AVPacket* pkt = av_packet_alloc();
		while (avcodec_receive_packet(enc->codecCtx, pkt) == 0) {
			av_packet_rescale_ts(pkt, enc->codecCtx->time_base, enc->stream->time_base);
			pkt->stream_index = enc->stream->index;
			av_interleaved_write_frame(enc->fmtCtx, pkt);
			av_packet_unref(pkt);
		}
		av_packet_free(&pkt);
	}
	avcodec_free_context(&enc->codecCtx);
	swr_free(&enc->swr);
	av_audio_fifo_free(enc->fifo);
	enc->fifo = nullptr;
}

// ---- the recording ----

struct RecordingRequest {
	bool screen = true;
	int window = -1;			// the app_server token of the window to record (the part of the screen it covers); -1: the desktop
	int quality = 1;
	bool stream = false;
	StreamSettings streamSettings;
};

// What a recording has open. The audio thread feeds `audio` while `active` is true; the video thread is its own.
struct Recording {
	std::mutex lock;
	std::atomic<bool> active{false};
	AVFormatContext* fmtCtx = nullptr;
	AudioEncoder audio;
	bool audioReady = false;
	bool streaming = false;
	std::string file;
};
Recording g_recording;

// The mix is made here, one block at a time.
MixLimiter g_limiter;
Equalizer g_equalizer;
uint32_t g_eqMade = 0;

// Gain, balance, mute, mix gain, equalizer, limiter and meters. Also runs on PipeWire's real time thread (see MixBus): nothing
// in here may allocate or block.
void MixBlock(float* block, int frames)
{
	// the source: gain, balance, mute
	const float gain = g_sourceMute.load() ? 0.0f : DbToLinear(g_sourceGainDb.load());
	const float pan = g_sourcePan.load();
	const float left = gain * (pan > 0 ? 1.0f - pan : 1.0f), right = gain * (pan < 0 ? 1.0f + pan : 1.0f);
	float peakL = 0, peakR = 0;
	for (int i = 0; i < frames; i++) {
		block[2 * i] *= left;
		block[2 * i + 1] *= right;
		peakL = std::max(peakL, fabsf(block[2 * i]));
		peakR = std::max(peakR, fabsf(block[2 * i + 1]));
	}
	AtomicMax(g_meterData.srcL, peakL);
	AtomicMax(g_meterData.srcR, peakR);
	AtomicMax(g_meterData.srcAllL, peakL);
	AtomicMax(g_meterData.srcAllR, peakR);

	// the mix: gain, equalizer, limiter
	const float mixGain = DbToLinear(g_mixGainDb.load());
	for (int i = 0; i < frames * 2; i++)
		block[i] *= mixGain;
	if (g_eqOn.load()) {
		const uint32_t generation = g_eqGeneration.load();
		if (g_eqMade != generation) {
			float gains[kEqBands];
			for (int i = 0; i < kEqBands; i++)
				gains[i] = g_eqGain[i].load();
			g_equalizer.Set(gains, (float)kRate);
			g_eqMade = generation;
		}
		g_equalizer.Process(block, frames);
	} else if (g_eqMade != 0) {
		g_equalizer.Reset();
		g_eqMade = 0;
	}
	float preL = 0, preR = 0;
	for (int i = 0; i < frames; i++) {
		preL = std::max(preL, fabsf(block[2 * i]));
		preR = std::max(preR, fabsf(block[2 * i + 1]));
	}
	AtomicMax(g_meterData.mixPreL, preL);
	AtomicMax(g_meterData.mixPreR, preR);
	AtomicMax(g_meterData.mixPreAll, std::max(preL, preR));
	float minGain = 1.0f;
	if (g_limiterOn.load())
		g_limiter.Process(block, frames, DbToLinear(g_ceilingDb.load()), g_releaseMs.load(), minGain);
	float postL = 0, postR = 0;
	for (int i = 0; i < frames; i++) {
		postL = std::max(postL, fabsf(block[2 * i]));
		postR = std::max(postR, fabsf(block[2 * i + 1]));
	}
	AtomicMax(g_meterData.mixPostL, postL);
	AtomicMax(g_meterData.mixPostR, postR);
	AtomicMax(g_meterData.mixPostAll, std::max(postL, postR));
	float low = g_meterData.minGain.load();
	while (minGain < low && !g_meterData.minGain.compare_exchange_weak(low, minGain)) {}
	low = g_meterData.minGainAll.load();
	while (minGain < low && !g_meterData.minGainAll.compare_exchange_weak(low, minGain)) {}
}

// A block of the finished mix goes into the recording and the stream.
void RecordBlock(const float* block, int frames, Recording& recording)
{
	if (recording.active.load()) {
		std::lock_guard<std::mutex> lock(recording.lock);
		if (recording.audioReady)
			EncodeAudio(&recording.audio, block, frames);
		if (recording.streaming && StreamActive())
			StreamPushAudio(block, (size_t)frames * kChannels * sizeof(float), AV_SAMPLE_FMT_FLT, kChannels, kRate);
	}
}

// The sound of the desktop: the monitor of the default output, from pw-cat, as raw float stereo on a pipe.
class DesktopSound {
public:
	bool Start()
	{
		int fds[2];
		if (pipe(fds) != 0)
			return false;
		fPid = fork();
		if (fPid < 0) {
			close(fds[0]);
			close(fds[1]);
			return false;
		}
		if (fPid == 0) {
			dup2(fds[1], 1);
			close(fds[0]);
			close(fds[1]);
			int null = open("/dev/null", O_WRONLY);
			if (null >= 0) {
				dup2(null, 2);
				close(null);
			}
			prctl(PR_SET_PDEATHSIG, SIGTERM);
			execlp("pw-cat", "pw-cat", "-r", "--raw", "-P", "{ stream.capture.sink=true node.latency=960/48000 }", "--rate", "48000",
				"--channels", "2", "--format", "f32", "-", (char*)nullptr);
			_exit(127);
		}
		close(fds[1]);
		fFile = fds[0];
		return true;
	}

	// Reads one block (blocks until it is there); false when pw-cat has ended.
	bool Read(float* block, int frames)
	{
		size_t want = (size_t)frames * kChannels * sizeof(float), have = 0;
		char* into = (char*)block;
		while (have < want) {
			ssize_t got = read(fFile, into + have, want - have);
			if (got <= 0)
				return false;
			have += got;
		}
		return true;
	}

	void Stop()
	{
		if (fPid > 0) {
			kill(fPid, SIGTERM);
			// (pw-cat can sit on its SIGTERM while nothing is playing: after a second it is killed, so hrecord can end)
			for (int waited = 0; waited < 100; waited++) {
				if (waitpid(fPid, nullptr, WNOHANG) == fPid) {
					fPid = -1;
					break;
				}
				usleep(10000);
			}
			if (fPid > 0) {
				kill(fPid, SIGKILL);
				waitpid(fPid, nullptr, 0);
				fPid = -1;
			}
		}
		if (fFile >= 0) {
			close(fFile);
			fFile = -1;
		}
	}

private:
	pid_t fPid = -1;
	int fFile = -1;
};

// ---- the video ----

struct VideoSession {
	AVStream* stream = nullptr;
	AVCodecContext* codecCtx = nullptr;
	bool nvenc = false;		// the picture goes through the graphics card's encoder (H.264); else MJPEG
	bool bgra = false;		// ... and it is given the screen's own pixels, which the card turns into YUV (no scaling, no stream)
	AVFrame* frame = nullptr;
	BBitmap* bitmap = nullptr;
	SwsContext* sws = nullptr;
	BRect frameRect;
	int width = 0, height = 0, outWidth = 0, outHeight = 0;
	const VideoProfile* profile = nullptr;
	std::thread thread;
	std::atomic<bool> stop{false};
	int64_t startUs = 0;
	std::atomic<long> frames{0};
	int window = -1;		// the window being recorded: its place on the screen is followed (its size is kept)
};

int64_t NowUs()
{
	return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void WritePackets(AVCodecContext* codecCtx, AVStream* stream, AVFormatContext* fmtCtx)
{
	AVPacket* pkt = av_packet_alloc();
	while (avcodec_receive_packet(codecCtx, pkt) == 0) {
		av_packet_rescale_ts(pkt, codecCtx->time_base, stream->time_base);
		pkt->stream_index = stream->index;
		std::lock_guard<std::mutex> lock(g_muxMutex);
		av_interleaved_write_frame(fmtCtx, pkt);
		av_packet_unref(pkt);
	}
	av_packet_free(&pkt);
}

// The part of the screen a window covers (its border and tab with it); false when it is gone or hidden.
bool WindowRect(int token, BRect* rect)
{
	client_window_info* info = get_window_info(token);
	if (info == nullptr)
		return false;
	const bool hidden = info->is_mini || info->show_hide_level > 0;
	const float border = ceilf(info->border_size);
	const float tab = ceilf(info->tab_height);
	*rect = BRect(info->window_left - border, info->window_top - border - tab, info->window_right + border,
		info->window_bottom + border);
	free(info);
	return !hidden && rect->IsValid();
}

// The token of the first normal window whose title holds this text (for "--window"); -1 when there is none.
int FindWindow(const std::string& text)
{
	int32 count = 0;
	int32* tokens = get_token_list(-1, &count);
	if (tokens == nullptr)
		return -1;
	int found = -1;
	for (int32 i = 0; i < count && found < 0; i++) {
		client_window_info* info = get_window_info(tokens[i]);
		if (info == nullptr)
			continue;
		if (info->feel == B_NORMAL_WINDOW_FEEL && info->name[0] != '\0' && strcasestr(info->name, text.c_str()) != nullptr
				&& info->show_hide_level <= 0 && !info->is_mini)
			found = info->server_token;
		free(info);
	}
	free(tokens);
	return found;
}

void VideoLoop(VideoSession* v, AVFormatContext* fmtCtx, bool streaming)
{
	BScreen screen(B_MAIN_SCREEN_ID);
	const int64_t frameUs = 1000000 / v->profile->fps;
	int64_t next = NowUs();
	long late = 0;
	while (!v->stop.load()) {
		const int64_t now = NowUs();
		if (now < next) {
			std::this_thread::sleep_for(std::chrono::microseconds(std::min<int64_t>(next - now, 20000)));
			continue;
		}
		next += frameUs;
		if (now - next > 5 * frameUs)
			next = now + frameUs;	// fell behind: skip ahead instead of rushing
		BRect rect = v->frameRect;
		if (v->window >= 0) {
			// the window's place now, with the size it had at the start (a window that is gone or hidden keeps the last place)
			BRect place;
			if (WindowRect(v->window, &place)) {
				const BRect all = screen.Frame();
				float left = place.left, top = place.top;
				left = std::max(all.left, std::min(left, all.right - v->width + 1));
				top = std::max(all.top, std::min(top, all.bottom - v->height + 1));
				rect = BRect(left, top, left + v->width - 1, top + v->height - 1);
				v->frameRect = rect;
			}
		}
		if (screen.ReadBitmap(v->bitmap, g_showCursor.load(), &rect) != B_OK) {
			late++;
			continue;
		}
		const uint8_t* source[1] = { (const uint8_t*)v->bitmap->Bits() };
		const int stride[1] = { (int)v->bitmap->BytesPerRow() };
		if (v->bgra) {
			// as they are: the card does the rest
			const size_t row = (size_t)v->width * 4;
			for (int y = 0; y < v->height; y++)
				memcpy(v->frame->data[0] + (size_t)y * v->frame->linesize[0], source[0] + (size_t)y * stride[0], row);
		} else {
			v->sws = sws_getCachedContext(v->sws, v->width, v->height, AV_PIX_FMT_BGRA, v->outWidth, v->outHeight,
				v->nvenc ? AV_PIX_FMT_YUV420P : AV_PIX_FMT_YUVJ420P, v->profile->swsFlags, nullptr, nullptr, nullptr);
			sws_scale(v->sws, source, stride, 0, v->height, v->frame->data, v->frame->linesize);
		}
		v->frame->pts = NowUs() - v->startUs;
		if (streaming && StreamActive())
			StreamPushVideo(v->frame, v->frame->pts);
		if (avcodec_send_frame(v->codecCtx, v->frame) == 0)
			WritePackets(v->codecCtx, v->stream, fmtCtx);
		v->frames++;
	}
	(void)late;
}

// Starts a recording: the file, the encoders, the stream. false (with a line printed) when it cannot.
bool StartRecording(const RecordingRequest& request, bool audioOnly, VideoSession* video)
{
	Recording& r = g_recording;
	const VideoProfile& profile = kVideoProfiles[std::max(0, std::min(2, request.quality))];

	time_t nowTime = time(nullptr);
	struct tm nowTm;
	localtime_r(&nowTime, &nowTm);
	char stamp[32];
	strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &nowTm);
	const char* home = getenv("HOME");
	r.file = std::string(home != nullptr && home[0] != 0 ? home : "/tmp") + "/hrecord_capture_" + stamp
		+ (audioOnly ? ".ogg" : ".mkv");

	AVFormatContext* fmtCtx = nullptr;
	if (avformat_alloc_output_context2(&fmtCtx, nullptr, audioOnly ? "ogg" : nullptr, r.file.c_str()) < 0) {
		std::cerr << "[-] Error: Failed to allocate the FFmpeg output context." << std::endl;
		return false;
	}

	int outWidth = 0, outHeight = 0;
	BRect frame;
	if (!audioOnly) {
		BScreen screen(B_MAIN_SCREEN_ID);
		if (!screen.IsValid()) {
			std::cerr << "[-] Error: Failed to reach the screen." << std::endl;
			avformat_free_context(fmtCtx);
			return false;
		}
		frame = screen.Frame();
		if (g_allMonitors) {
			BScreen next(B_MAIN_SCREEN_ID);
			for (int i = 0; i < 16 && next.SetToNext() == B_OK; i++)
				frame = frame | next.Frame();
		}
		video->window = -1;
		if (request.window >= 0) {
			BRect window;
			if (WindowRect(request.window, &window) && (window & frame).IsValid()) {
				frame = window & frame;
				video->window = request.window;
				std::cout << "[i] Recording the window; what covers it is recorded too." << std::endl;
			} else
				std::cout << "[i] The window is not on the screen: recording the desktop." << std::endl;
		}
		video->frameRect = frame;
		video->width = frame.IntegerWidth() + 1;
		video->height = frame.IntegerHeight() + 1;
		outWidth = video->width;
		outHeight = video->height;
		int longEdge = std::max(outWidth, outHeight);
		if (profile.maxDimension > 0 && longEdge > profile.maxDimension) {
			double scale = (double)profile.maxDimension / longEdge;
			outWidth = (int)(outWidth * scale);
			outHeight = (int)(outHeight * scale);
		}
		outWidth -= outWidth % 2;
		outHeight -= outHeight % 2;
		outWidth = std::max(outWidth, 2);
		outHeight = std::max(outHeight, 2);
	}

	// the card's encoder does the picture when there is one (the file takes H.264 then: smaller, and no work for the processor)
	const bool useNvenc = !audioOnly && Nvenc::Available();
	r.streaming = false;
	if (request.stream) {
		std::string error;
		if (audioOnly) {
			std::cerr << "[-] Error: --stream needs the screen as well; leave out --audioonly." << std::endl;
			avformat_free_context(fmtCtx);
			return false;
		}
		if (!StreamStart(request.streamSettings, outWidth, outHeight, profile.fps, !useNvenc, &error)) {
			std::cerr << "[-] Error: Could not start the stream: " << error << std::endl;
			avformat_free_context(fmtCtx);
			return false;
		}
		r.streaming = true;
		const std::string& url = request.streamSettings.url;
		std::cout << "[+] Streaming to " << url.substr(0, url.find('/', 8)) << "/... (" << request.streamSettings.videoKbps
			<< " kbps video, " << request.streamSettings.audioKbps << " kbps audio, " << (useNvenc ? std::string("NVENC") : "x264 " + request.streamSettings.preset)
			<< ")" << std::endl;
	}

	r.audio = AudioEncoder();
	r.audioReady = SetupAudioEncoder(fmtCtx, &r.audio);
	if (!r.audioReady && audioOnly) {
		std::cerr << "[-] Error: --audioonly needs the audio encoder, which could not be set up." << std::endl;
		avformat_free_context(fmtCtx);
		StreamStop();
		return false;
	}

	if (!audioOnly) {
		const bool globalHeader = (fmtCtx->oformat->flags & AVFMT_GLOBALHEADER) != 0;
		video->codecCtx = nullptr;
		if (useNvenc) {
			Nvenc::Options o;
			o.width = outWidth;
			o.height = outHeight;
			o.fps = profile.fps;
			o.qp = request.quality <= 0 ? 32 : (request.quality == 1 ? 27 : 22);
			o.keyint = profile.fps * 2;
			o.globalHeader = globalHeader;
			// The card can take the screen's pixels as they are and do the colour change itself. That works when nothing is
			// made smaller and the picture is not also streamed (the stream takes YUV); else, or when the card will not, the
			// processor does the change as before. HRECORD_NO_BGRA=1 turns it off.
			const char* noBgra = getenv("HRECORD_NO_BGRA");
			if (!request.stream && outWidth == video->width && outHeight == video->height
					&& (noBgra == nullptr || noBgra[0] == 0 || noBgra[0] == '0')) {
				o.bgra = true;
				video->codecCtx = Nvenc::Open(o);
				video->bgra = video->codecCtx != nullptr;
				o.bgra = false;
			}
			if (video->codecCtx == nullptr)
				video->codecCtx = Nvenc::Open(o);
			video->nvenc = video->codecCtx != nullptr;
			if (video->nvenc)
				std::cout << (video->bgra ? "[i] Video: NVIDIA NVENC (H.264), the card changes the colours."
					: "[i] Video: NVIDIA NVENC (H.264).") << std::endl;
		}
		if (video->codecCtx == nullptr) {
			const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
			if (!codec) {
				std::cerr << "[-] Error: MJPEG encoder not found." << std::endl;
				StreamStop();
				return false;
			}
			video->codecCtx = avcodec_alloc_context3(codec);
			video->codecCtx->width = outWidth;
			video->codecCtx->height = outHeight;
			video->codecCtx->time_base = {1, 1000000};
			video->codecCtx->framerate = {profile.fps, 1};
			video->codecCtx->pix_fmt = AV_PIX_FMT_YUVJ420P;
			video->codecCtx->flags |= AV_CODEC_FLAG_QSCALE;
			video->codecCtx->global_quality = FF_QP2LAMBDA * profile.jpegQScale;
			video->codecCtx->thread_type = FF_THREAD_SLICE;
			video->codecCtx->thread_count = 0;
			if (avcodec_open2(video->codecCtx, codec, nullptr) < 0) {
				std::cerr << "[-] Error: Cannot open the video encoder." << std::endl;
				StreamStop();
				return false;
			}
			std::cout << "[i] Video: MJPEG." << std::endl;
		}
		video->stream = avformat_new_stream(fmtCtx, video->codecCtx->codec);
		if (!video->stream || avcodec_parameters_from_context(video->stream->codecpar, video->codecCtx) < 0) {
			std::cerr << "[-] Error: Cannot add the video to the file." << std::endl;
			StreamStop();
			return false;
		}
		video->outWidth = outWidth;
		video->outHeight = outHeight;
		video->profile = &profile;
		video->frame = av_frame_alloc();
		video->frame->format = video->bgra ? AV_PIX_FMT_BGRA : (video->nvenc ? AV_PIX_FMT_YUV420P : video->codecCtx->pix_fmt);
		video->frame->width = outWidth;
		video->frame->height = outHeight;
		if (av_image_alloc(video->frame->data, video->frame->linesize, outWidth, outHeight, video->codecCtx->pix_fmt, 32) < 0) {
			std::cerr << "[-] Error: Could not allocate the video buffers." << std::endl;
			StreamStop();
			return false;
		}
		video->bitmap = new BBitmap(BRect(0, 0, video->width - 1, video->height - 1), B_RGB32);
		if (video->bitmap->InitCheck() != B_OK) {
			std::cerr << "[-] Error: Could not allocate the screen capture bitmap." << std::endl;
			StreamStop();
			return false;
		}
	}

	if (!(fmtCtx->oformat->flags & AVFMT_NOFILE) && avio_open(&fmtCtx->pb, r.file.c_str(), AVIO_FLAG_WRITE) < 0) {
		std::cerr << "[-] Error: Failed to open the output file." << std::endl;
		StreamStop();
		return false;
	}
	if (avformat_write_header(fmtCtx, nullptr) < 0) {
		std::cerr << "[-] Error: Failed writing the file headers." << std::endl;
		StreamStop();
		return false;
	}
	r.fmtCtx = fmtCtx;

	if (audioOnly)
		std::cout << "[+] Desktop Audio Recording Started!" << std::endl;
	else if (r.audioReady)
		std::cout << "[+] Screen + Desktop Audio Recording Started!" << std::endl;
	else
		std::cout << "[+] Screen Recording Started!" << std::endl;

	if (!audioOnly) {
		video->startUs = NowUs();
		video->thread = std::thread(VideoLoop, video, fmtCtx, r.streaming);
	}
	r.active = true;
	return true;
}

void StopRecording(VideoSession* video)
{
	Recording& r = g_recording;
	if (r.fmtCtx == nullptr)
		return;
	r.active = false;
	if (video->thread.joinable()) {
		video->stop = true;
		video->thread.join();
	}
	{
		std::lock_guard<std::mutex> lock(r.lock);
		if (r.audioReady)
			FinishAudio(&r.audio);
		r.audioReady = false;
	}
	if (video->codecCtx != nullptr) {
		avcodec_send_frame(video->codecCtx, nullptr);
		WritePackets(video->codecCtx, video->stream, r.fmtCtx);
	}
	if (r.streaming) {
		StreamStop();
		r.streaming = false;
	}
	av_write_trailer(r.fmtCtx);
	if (!(r.fmtCtx->oformat->flags & AVFMT_NOFILE))
		avio_closep(&r.fmtCtx->pb);
	avformat_free_context(r.fmtCtx);
	r.fmtCtx = nullptr;
	if (video->codecCtx != nullptr)
		avcodec_free_context(&video->codecCtx);
	if (video->frame != nullptr) {
		av_freep(&video->frame->data[0]);
		av_frame_free(&video->frame);
	}
	delete video->bitmap;
	video->bitmap = nullptr;
	if (video->sws != nullptr) {
		sws_freeContext(video->sws);
		video->sws = nullptr;
	}
	video->stop = false;
	video->nvenc = false;
	std::cout << "[+] Output written to '" << r.file << "' successfully!" << std::endl;
}

// ---- the control channel, and the meter lines ----

std::mutex g_requestMutex;
bool g_recordRequested = false, g_stopRequested = false;
RecordingRequest g_request, g_pending;
StreamSettings g_pendingStream;
bool g_pendingStreamOn = false;
int g_pendingWindow = -1;

void ControlLoop()
{
	char line[512];
	while (fgets(line, sizeof(line), stdin) != nullptr) {
		int n = 0, v = 0;
		float f = 0;
		if (sscanf(line, "gain %d %f", &n, &f) == 2) {
			if (n == 1) g_sourceGainDb = f;
		} else if (sscanf(line, "pan %d %f", &n, &f) == 2) {
			if (n == 1) g_sourcePan = std::max(-1.0f, std::min(1.0f, f));
		} else if (sscanf(line, "mute %d %d", &n, &v) == 2) {
			if (n == 1) g_sourceMute = v != 0;
		} else if (sscanf(line, "solo %d %d", &n, &v) == 2) {
			// (one source: solo changes nothing)
		} else if (sscanf(line, "mixgain %f", &f) == 1) {
			g_mixGainDb = f;
		} else if (sscanf(line, "ceiling %f", &f) == 1) {
			g_ceilingDb = std::min(0.0f, f);
		} else if (sscanf(line, "release %f", &f) == 1) {
			g_releaseMs = f;
		} else if (sscanf(line, "limiter %d", &v) == 1) {
			g_limiterOn = v != 0;
		} else if (sscanf(line, "eq %d", &v) == 1) {
			g_eqOn = v != 0;
			g_eqGeneration++;
		} else if (sscanf(line, "eqband %d %f", &n, &f) == 2 && n >= 1 && n <= kEqBands) {
			g_eqGain[n - 1] = std::max(-kEqRange, std::min(kEqRange, f));
			g_eqGeneration++;
		} else if (sscanf(line, "cursor %d", &v) == 1) {
			g_showCursor = v != 0;
		} else if (sscanf(line, "capwindow %d", &n) == 1) {
			g_pendingWindow = n;
		} else if (sscanf(line, "record %d %d", &n, &v) == 2) {
			std::lock_guard<std::mutex> lock(g_requestMutex);
			g_pending.screen = n != 0;
			g_pending.window = g_pendingWindow;
			g_pending.quality = v;
			g_pending.stream = g_pendingStreamOn;
			g_pending.streamSettings = g_pendingStream;
			g_recordRequested = true;
		} else if (strncmp(line, "stoprecord", 10) == 0) {
			std::lock_guard<std::mutex> lock(g_requestMutex);
			g_stopRequested = true;
		} else if (strncmp(line, "nostream", 8) == 0) {
			g_pendingStreamOn = false;
		} else if (strncmp(line, "stream ", 7) == 0) {
			int video = 0, audio = 0, key = 0;
			char preset[32] = {0}, address[1024] = {0};
			if (sscanf(line, "stream %d %d %31s %d %1023s", &video, &audio, preset, &key, address) == 5) {
				g_pendingStream.videoKbps = video;
				g_pendingStream.audioKbps = audio;
				g_pendingStream.preset = preset;
				g_pendingStream.keyintSeconds = key;
				g_pendingStream.url = address;
				g_pendingStreamOn = true;
			}
		} else if (strncmp(line, "quit", 4) == 0) {
			g_quit = true;
			return;
		}
		// (the commands about audio sources and the input hub have nothing to do here: there is one source, the desktop's sound)
	}
	g_quit = true;		// the program that started hrecord has gone
}

void MeterReporterLoop()
{
	while (!g_quit.load()) {
		for (int waited = 0; waited < g_meterMs.load() && !g_quit.load(); waited += 10)
			usleep(10000);
		if (g_quit.load())
			break;
		char line[512];
		int len = snprintf(line, sizeof(line), "[meter]");
		if (g_meterData.srcActive.load()) {
			float l = g_meterData.srcL.exchange(0.0f), r = g_meterData.srcR.exchange(0.0f);
			len += snprintf(line + len, sizeof(line) - len, " #1 %.1f %.1f", LinearToDb(l), LinearToDb(r));
		}
		float preL = g_meterData.mixPreL.exchange(0.0f), preR = g_meterData.mixPreR.exchange(0.0f);
		float postL = g_meterData.mixPostL.exchange(0.0f), postR = g_meterData.mixPostR.exchange(0.0f);
		float gain = g_meterData.minGain.exchange(1.0f);
		snprintf(line + len, sizeof(line) - len, " | mix before %.1f %.1f after %.1f %.1f dBFS | limiter %.1f dB",
			LinearToDb(preL), LinearToDb(preR), LinearToDb(postL), LinearToDb(postR), LinearToDb(gain));
		std::cout << line << std::endl;
	}
}

void SignalHandler(int) { g_quit = true; }

int StopRunning()
{
	// "hrecord stop": an interrupt to every other hrecord (the one that records ends cleanly on it)
	bool found = false;
	DIR* proc = opendir("/proc");
	if (proc == nullptr)
		return -1;
	while (struct dirent* entry = readdir(proc)) {
		int pid = atoi(entry->d_name);
		if (pid <= 0 || pid == getpid())
			continue;
		char path[64];
		snprintf(path, sizeof(path), "/proc/%d/comm", pid);
		FILE* file = fopen(path, "r");
		if (file == nullptr)
			continue;
		char name[64] = {0};
		if (fgets(name, sizeof(name), file) != nullptr) {
			name[strcspn(name, "\n")] = 0;
			if (strcmp(name, "hrecord") == 0) {
				kill(pid, SIGINT);
				found = true;
			}
		}
		fclose(file);
	}
	closedir(proc);
	if (found) {
		std::cout << "[+] Sent stop signal to recording instance." << std::endl;
		return 0;
	}
	std::cerr << "[-] Error: No active hrecord recording session found." << std::endl;
	return -1;
}

}	// namespace

int main(int argc, char* argv[])
{
	std::string windowText;
	bool allAudio = false, audioOnly = false, standby = false, wantStream = false, stopRequested = false, listInputs = false;
	int profileIndex = 1;
	StreamSettings streamSettings;

	if (argc >= 2 && strcmp(argv[1], "--detect-stream") == 0) {
		std::string path, version;
		if (StreamAddonAvailable(&path, &version))
			std::cout << "stream on " << (version.empty() ? "?" : version) << std::endl;
		else
			std::cout << "stream off" << std::endl;
		return 0;
	}
	if (argc >= 2 && strcmp(argv[1], "--detect-realtime") == 0) {
		// (PipeWire sets its own buffers; there is nothing to detect)
		std::cout << "realtime off unknown" << std::endl;
		return 0;
	}

	for (int i = 1; i < argc; i++) {
		const std::string a = argv[i];
		if (a == "stop") stopRequested = true;
		else if (a == "--allaudio") allAudio = true;
		else if (a == "start" || a == "--realtime") {}
		else if (a == "--audioonly" || a == "--audoonly") audioOnly = true;
		else if (a == "--standby") standby = true;
		else if (a == "--meter") g_meter = true;
		else if (a == "--meter-ms" && i + 1 < argc) g_meterMs = std::max(20, atoi(argv[++i]));
		else if (a == "--control") g_control = true;
		else if (a == "--list-audio-inputs") listInputs = true;
		else if (a == "--cursor") g_showCursor = true;
		else if (a == "--all-monitors") g_allMonitors = true;
		else if (a == "--low") profileIndex = 0;
		else if (a == "--medium") profileIndex = 1;
		else if (a == "--high") profileIndex = 2;
		else if (a == "--no-limiter") g_limiterOn = false;
		else if (a == "--ceiling" && i + 1 < argc) g_ceilingDb = std::min(0.0f, (float)atof(argv[++i]));
		else if (a == "--mix-gain" && i + 1 < argc) g_mixGainDb = (float)atof(argv[++i]);
		else if (a == "--source-gain" && i + 1 < argc) {
			int n = 0;
			float db = 0;
			if (sscanf(argv[++i], "%d=%f", &n, &db) == 2 && n == 1)
				g_sourceGainDb = db;
		} else if (a == "--stream" && i + 1 < argc) {
			streamSettings.url = argv[++i];
			wantStream = true;
		} else if (a == "--stream-env") {
			const char* fromEnv = getenv("HRECORD_STREAM_URL");
			if (fromEnv == nullptr || fromEnv[0] == 0) {
				std::cerr << "[-] Error: --stream-env: HRECORD_STREAM_URL is not set." << std::endl;
				return -1;
			}
			streamSettings.url = fromEnv;
			wantStream = true;
		} else if (a == "--stream-bitrate" && i + 1 < argc) streamSettings.videoKbps = atoi(argv[++i]);
		else if (a == "--stream-audio-bitrate" && i + 1 < argc) streamSettings.audioKbps = atoi(argv[++i]);
		else if (a == "--stream-preset" && i + 1 < argc) streamSettings.preset = argv[++i];
		else if (a == "--stream-keyint" && i + 1 < argc) streamSettings.keyintSeconds = atoi(argv[++i]);
		else if (a == "--window" && i + 1 < argc) windowText = argv[++i];
		else if (a == "--logfps" || a == "--tiled-capture" || a == "--direct-tiled-capture" || a == "--direct-raw-capture"
				|| a == "--raw-capture" || a == "--experimental-screen-capture" || a == "--hybrid-capture"
				|| a == "--screen-capture-rcserver-method") {}
		else {
			std::cout << "Usage: hrecord [start|stop] [--low|--medium|--high] [--audioonly] [--all-monitors] [--cursor] "
				"[--standby --meter --meter-ms <n> --control] [--no-limiter] [--ceiling <dB>] [--mix-gain <dB>] "
				"[--source-gain 1=<dB>] [--stream <rtmp[s]://... | rtsp://...> | --stream-env] [--stream-bitrate <kbps>] "
				"[--stream-audio-bitrate <kbps>] [--stream-preset <x264 preset>] [--stream-keyint <seconds>] "
				"[--window <text in a window's title>] [--list-audio-inputs] [--detect-stream]" << std::endl;
			return 0;
		}
	}

	if (stopRequested)
		return StopRunning();
	if (listInputs) {
		std::cout << "Desktop sound (what the default output plays, from PipeWire)" << std::endl;
		return 0;
	}

	av_log_set_level(AV_LOG_ERROR);
	signal(SIGINT, SignalHandler);
	signal(SIGTERM, SignalHandler);
	signal(SIGHUP, SignalHandler);
	signal(SIGPIPE, SIG_IGN);
	g_meterData.Reset();
	for (int i = 0; i < kEqBands; i++)
		g_eqGain[i] = 0.0f;

	// (HRECORD_SIGNATURE: for testing a second copy beside a running one; hrecord starts once at a time)
	const char* signature = getenv("HRECORD_SIGNATURE");
	BApplication app(signature != nullptr && signature[0] != 0 ? signature : "application/x-vnd.hrecord");

	if (g_control)
		std::thread(ControlLoop).detach();

	g_limiter.Init((float)kRate, 5.0f);
	DesktopSound sound;
	const bool mixing = allAudio && MixBus::Start(MixBlock);
	if (mixing) {
		std::cout << "[+] The programs that play go through the mix: what you hear is what the equalizer and the limiter give."
			<< std::endl;
	} else {
		if (allAudio)
			std::cerr << "[!] Warning: Could not set up the mix; what you hear stays as it is." << std::endl;
		if (!sound.Start()) {
			std::cerr << "[-] Error: Could not start pw-cat to read the desktop sound (is PipeWire running?)." << std::endl;
			return -1;
		}
	}

	VideoSession video;
	std::thread meterThread;
	if (g_meter)
		meterThread = std::thread(MeterReporterLoop);

	// the desktop sound is read all the time: the meters follow it, and a recording takes it from here
	std::thread audioThread([&]() {
		std::vector<float> block((size_t)kBlockFrames * kChannels);
		bool announced = false;
		while (!g_quit.load()) {
			if (mixing ? !MixBus::Read(block.data(), kBlockFrames) : !sound.Read(block.data(), kBlockFrames)) {
				if (!g_quit.load())
					std::cerr << "[-] Error: The desktop sound stopped." << std::endl;
				g_quit = true;
				break;
			}
			if (!announced) {
				announced = true;
				g_meterData.srcActive = true;
				std::cout << "[+] Tapped source #1: \"Desktop sound\"" << std::endl;
				if (standby)
					std::cout << "[+] Standby: every audio source is connected; recording starts on request." << std::endl;
			}
			if (!mixing)
				MixBlock(block.data(), kBlockFrames);
			RecordBlock(block.data(), kBlockFrames, g_recording);
		}
	});

	if (!standby) {
		// "hrecord start": records until it is stopped
		RecordingRequest request;
		request.quality = profileIndex;
		request.screen = !audioOnly;
		if (!windowText.empty()) {
			request.window = FindWindow(windowText);
			if (request.window < 0)
				std::cout << "[i] No window has \"" << windowText << "\" in its title: recording the desktop." << std::endl;
		}
		request.stream = wantStream;
		request.streamSettings = streamSettings;
		bool started = StartRecording(request, audioOnly, &video);
		if (!started)
			g_quit = true;
		while (!g_quit.load())
			usleep(100000);
		if (started)
			StopRecording(&video);
	} else {
		bool recording = false;
		while (!g_quit.load()) {
			RecordingRequest request;
			bool start = false, stop = false;
			{
				std::lock_guard<std::mutex> lock(g_requestMutex);
				if (g_recordRequested) {
					request = g_pending;
					g_recordRequested = false;
					start = true;
				}
				if (g_stopRequested) {
					g_stopRequested = false;
					stop = true;
				}
			}
			if (start && !recording) {
				recording = StartRecording(request, !request.screen, &video);
				if (!recording)
					std::cout << "[+] Recording ended; the audio sources are still connected." << std::endl;
			}
			if (stop && recording) {
				StopRecording(&video);
				recording = false;
				std::cout << "[+] Recording ended; the audio sources are still connected." << std::endl;
			}
			usleep(50000);
		}
		if (recording)
			StopRecording(&video);
		std::cout << "[+] Standby ended." << std::endl;
	}

	g_quit = true;
	if (mixing)
		MixBus::Stop();		// (the programs get their way to the output back)
	sound.Stop();
	audioThread.join();
	if (meterThread.joinable())
		meterThread.join();
	return 0;
}
