#pragma once
#include <string>

// Opens a web address in the user's browser.
bool OpenUrl(const std::string & url);
// Opens a directory in the system's file manager.
bool OpenDirectory(const std::string & utf8Path);
// Opens a file with the program the system uses for its type.
bool OpenFile(const std::string & utf8Path);
// OpenUrl, or OpenFile when file is true, from any thread: it runs on the main thread, without waiting for it.
void QueueOpen(const std::string & target, bool file);
