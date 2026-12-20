#pragma once

// Fix for the game crashing a few seconds after the audio output device goes away
// (headphones unplugged, a USB/Bluetooth headset switched off, every output disabled).
// See AudioDeviceLossFix.cpp for the mechanism. Controlled by FixAudioDeviceLossCrash.
namespace AudioDeviceLossFix
{
	// Loads XAudio2_7.dll (the game's XACT engine uses it) and patches its stopped-engine
	// commit path. Call once from the init thread, before the game creates its audio engine.
	void Install();
}
