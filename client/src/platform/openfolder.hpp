#pragma once
#include <string>

namespace plat {

// Opens a folder in the OS file manager (explorer / xdg-open / open): the missing-navmesh screen's "Open folder" (kenshi-uqidk). The folder is
// created first when it does not exist yet, so the manager has something to show. False with err when the manager could not be started.
bool openFolder(const std::string& path, std::string& err);

}
