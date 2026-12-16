/*
 * The NVIDIA video encoder (NVENC) of the graphics card, through FFmpeg's h264_nvenc, for hrecord on Vitruvian.
 *
 * Nvenc::Available() asks once whether it works here (an NVIDIA card with its driver; it opens a small test encoder), so that
 * hrecord can use it and fall back to the processor's encoders (x264 for the stream, MJPEG for the file) when it does not.
 * HRECORD_NO_NVENC=1 in the environment turns it off.
 *
 * The functions at the end have the shape of the H.264 add-on's (hrecord_x264.h), so that the stream takes either.
 */
#ifndef HRECORD_NVENC_BACKEND_H
#define HRECORD_NVENC_BACKEND_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
}

namespace Nvenc {

struct Options {
	int width = 0, height = 0, fps = 30;
	int kbps = 0;			// > 0: an average bit rate (the stream); 0: a constant quality (qp) instead
	int qp = 26;
	int keyint = 60;
	const char* preset = "p4";
	bool fullRange = false;
	bool globalHeader = false;	// the headers go in extradata only (a file), not in front of every key frame
	bool bgra = false;		// the frames come as BGRA, and the card changes them to YUV itself (no work for the processor)
};

// An opened encoder, or NULL.
inline AVCodecContext* Open(const Options& o)
{
	const AVCodec* codec = avcodec_find_encoder_by_name("h264_nvenc");
	if (codec == nullptr)
		return nullptr;
	AVCodecContext* c = avcodec_alloc_context3(codec);
	if (c == nullptr)
		return nullptr;
	c->width = o.width;
	c->height = o.height;
	c->time_base = {1, 1000000};
	c->framerate = {o.fps, 1};
	c->pix_fmt = o.bgra ? AV_PIX_FMT_BGRA : AV_PIX_FMT_YUV420P;
	c->gop_size = o.keyint > 0 ? o.keyint : o.fps * 2;
	c->max_b_frames = 0;
	c->colorspace = AVCOL_SPC_SMPTE170M;
	c->color_range = o.fullRange ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
	if (o.globalHeader)
		c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
	av_opt_set(c->priv_data, "preset", o.preset, 0);
	av_opt_set(c->priv_data, "tune", "ll", 0);
	av_opt_set(c->priv_data, "zerolatency", "1", 0);
	if (o.kbps > 0) {
		c->bit_rate = (int64_t)o.kbps * 1000;
		c->rc_max_rate = c->bit_rate;
		c->rc_buffer_size = (int)c->bit_rate;
		av_opt_set(c->priv_data, "rc", "cbr", 0);
	} else {
		av_opt_set(c->priv_data, "rc", "constqp", 0);
		av_opt_set_int(c->priv_data, "qp", o.qp, 0);
	}
	if (avcodec_open2(c, codec, nullptr) < 0) {
		avcodec_free_context(&c);
		return nullptr;
	}
	return c;
}

// Does the card encode here? (decided once)
inline bool Available()
{
	static int known = -1;
	if (known < 0) {
		const char* off = getenv("HRECORD_NO_NVENC");
		if (off != nullptr && off[0] != 0 && off[0] != '0')
			known = 0;
		else {
			Options o;
			o.width = 256;
			o.height = 256;
			AVCodecContext* c = Open(o);
			known = c != nullptr ? 1 : 0;
			if (c != nullptr)
				avcodec_free_context(&c);
		}
	}
	return known == 1;
}

// ---- the add-on's functions, on this encoder ----

struct Encoder {
	AVCodecContext* context = nullptr;
	AVFrame* frame = nullptr;
	AVPacket* packet = nullptr;
	std::vector<uint8_t> headers;
	std::vector<uint8_t> out;
	int64_t sentFrames = 0;
	bool flushing = false;
};

inline void* StreamOpen(int width, int height, int fps, int kbps, int keyint, const char*, int fullRange, const uint8_t** headers,
	int* headersSize)
{
	Options o;
	o.width = width;
	o.height = height;
	o.fps = fps;
	o.kbps = kbps;
	o.keyint = keyint;
	o.fullRange = fullRange != 0;
	o.globalHeader = true;		// (the stream wants the headers apart, as x264 gives them)
	AVCodecContext* c = Open(o);
	if (c == nullptr)
		return nullptr;
	Encoder* e = new Encoder();
	e->context = c;
	e->frame = av_frame_alloc();
	e->packet = av_packet_alloc();
	e->frame->format = AV_PIX_FMT_YUV420P;
	e->frame->width = width;
	e->frame->height = height;
	if (c->extradata != nullptr && c->extradata_size > 0)
		e->headers.assign(c->extradata, c->extradata + c->extradata_size);
	*headers = e->headers.empty() ? nullptr : e->headers.data();
	*headersSize = (int)e->headers.size();
	return e;
}

inline int Take(Encoder* e, const uint8_t** out, int* keyframe, int64_t* ptsUs, int64_t* dtsUs)
{
	int r = avcodec_receive_packet(e->context, e->packet);
	if (r < 0)
		return 0;
	e->out.assign(e->packet->data, e->packet->data + e->packet->size);
	*out = e->out.data();
	*keyframe = (e->packet->flags & AV_PKT_FLAG_KEY) ? 1 : 0;
	*ptsUs = e->packet->pts;
	*dtsUs = e->packet->dts;
	int size = e->packet->size;
	av_packet_unref(e->packet);
	return size;
}

inline int StreamEncode(void* encoder, const uint8_t* const planes[3], const int strides[3], int64_t ptsUs, const uint8_t** out,
	int* keyframe, int64_t* outPtsUs, int64_t* outDtsUs)
{
	Encoder* e = (Encoder*)encoder;
	e->frame->data[0] = (uint8_t*)planes[0];
	e->frame->data[1] = (uint8_t*)planes[1];
	e->frame->data[2] = (uint8_t*)planes[2];
	e->frame->linesize[0] = strides[0];
	e->frame->linesize[1] = strides[1];
	e->frame->linesize[2] = strides[2];
	e->frame->pts = ptsUs;
	if (avcodec_send_frame(e->context, e->frame) < 0)
		return -1;
	return Take(e, out, keyframe, outPtsUs, outDtsUs);
}

inline int StreamFlush(void* encoder, const uint8_t** out, int* keyframe, int64_t* outPtsUs, int64_t* outDtsUs)
{
	Encoder* e = (Encoder*)encoder;
	if (!e->flushing) {
		e->flushing = true;
		avcodec_send_frame(e->context, nullptr);
	}
	return Take(e, out, keyframe, outPtsUs, outDtsUs);
}

inline void StreamClose(void* encoder)
{
	Encoder* e = (Encoder*)encoder;
	if (e == nullptr)
		return;
	av_packet_free(&e->packet);
	av_frame_free(&e->frame);		// (its planes were the caller's)
	avcodec_free_context(&e->context);
	delete e;
}

}	// namespace Nvenc

#endif
