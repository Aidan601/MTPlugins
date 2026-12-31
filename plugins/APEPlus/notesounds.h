#pragma once
// Plays the sound notetracks of the xanim in APE's preview.
#include <string>

namespace ba::notesounds
{
// Reads [notesounds] from APEPlus.ini and resolves the preview globals. APE main thread, OnLoad.
void Install();
// Follows the preview's play position and starts the sounds of the notes it passed. APE main thread, OnTick.
void Tick();
// The preview's sound switch ([notesounds] enabled): notes, weapon sounds and the fx player's. SetOn saves it. APE main thread.
bool On();
void SetOn(bool on);
// Where the sounds are heard: outdoor, indoor or underwater, it picks the alias rows by their contexts. False for another name.
const char* Environment();
bool SetEnvironment(const std::string& name);
// Plays a sound alias; keep = an anim change does not stop it (the weapon preview's fire and reload sounds). APE main thread.
void PlayAlias(const std::string& alias, bool keep = true);
// Starts an alias as a loop (one voice per alias) and stops every voice of an alias: the fx player's follow sounds.
void PlayAliasLoop(const std::string& alias, bool keep = false);
void StopAliasVoices(const std::string& alias);
// Decodes the files of an alias, so its first play starts at once. APE main thread.
void LoadAlias(const std::string& alias);
// The fire loop of a full auto gun, one shot every that many seconds: the loop file joins the start file at the second shot.
// EndAliasShots ends it with its release file at the next shot, last also stops a loop that has no start file.
void PlayAliasShots(const std::string& alias, double seconds);
void EndAliasShots(const std::string& alias, bool last);
// Sound notes of the anim the preview plays now (GDT sound notes and exported sndnt# notetracks), -1 before one is read.
int SoundNoteCount();
// Stops every voice, joins the loader thread and releases XAudio2. Plugin OnUnload.
void Shutdown();
// Handles "notesounds [status|on|off|dump|reindex|play <alias>|stop]", false when the command is not ours.
bool Command(const std::string& command, std::string& reply);
}
