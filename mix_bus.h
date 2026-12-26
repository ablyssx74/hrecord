// The sound of the mix on Vitruvian: every program that plays to the default output is moved to an input of hrecord's own
// ("hrecord Mix"), and what hrecord makes of it (gain, equalizer, limiter) is played to that output. What Haiku's hrecord does
// by rewiring the Media Kit, done with PipeWire.
#ifndef HRECORD_MIX_BUS_H
#define HRECORD_MIX_BUS_H

#include <stddef.h>

namespace MixBus {

// Changes a block of interleaved stereo float frames (48 kHz) into what is heard. Runs on PipeWire's real time thread: it must
// not allocate or block.
typedef void (*ProcessFunc)(float* block, int frames);

// Starts the mix and takes over the programs that play. false when PipeWire has no place for it (nothing is changed then).
bool Start(ProcessFunc process);

// Reads the next `frames` frames of the processed mix (what a recording takes); waits for them. Silence comes when the output
// is not running, so that a recording keeps its length. false once the mix has ended.
bool Read(float* block, int frames);

// Gives every program its way to the output back, and ends the mix.
void Stop();

}	// namespace MixBus

#endif	// HRECORD_MIX_BUS_H
