#pragma once

#include "EmulatorProxy.hpp"
#include "KrecParser.hpp"

namespace KailleraExport
{

void InitializePifReplay(const KrecData* krecData);
// A late joiner's replay starts from the state they joined from (inflated
// from KrecData::joinState). The first controller read hands it to the core,
// which loads it at its next safe point, and plays nothing; the first read
// after the load plays the first record, as the app's playback does. state
// must stay valid until the export ends. Call after InitializePifReplay.
void SetPifReplayJoinState(EmulatorProxy::CoreDoCommandFn doCommand, std::vector<unsigned char>* state);
// the core finished loading a state, or failed to; a failure ends the replay
void PifReplayStateLoaded(bool loaded);
// has loaded called when that state was, or null; call after InitializePifReplay
void SetPifReplayStateLoadedCallback(void (*loaded)(void));
// the core refused that state
bool PifReplayJoinStateFailed(void);
void ResetPifReplayFrameSync(void);
// input records the replay has read
int GetPifReplayFrameIndex(void);
// once at the end of every frame: the ports the match's paks were in for the
// next one, or -1 to leave them (as n02::playbackPakMapAtFrameEnd)
int GetPifReplayPakMapAtFrameEnd(void);
bool IsPifReplayFinished(void);
// after GetPifReplayPakMapAtFrameEnd: has the game stopped reading its
// controllers, so that it won't get to the end of the replay? The number of
// frames can't tell: many games read them in every second frame only, and
// loading screens may not read them at all.
bool HasPifReplayStalled(void);
// Takes each frame's 4 inputs (buttons << 16 | stickX << 8 | stickY) from
// source instead of the krec's records; call after InitializePifReplay.
void SetPifReplayInputSource(void (*source)(uint32_t inputs[4]));
void PifReplayCallback(struct pif* pifState);

} // namespace KailleraExport
