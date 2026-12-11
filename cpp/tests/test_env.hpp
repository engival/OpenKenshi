#pragma once

// POSIX setenv / unsetenv for every test: MinGW UCRT has neither (kenshi-k16.6.487, kenshi-k16.6.902). On Windows an empty
// _putenv_s value removes the variable, so setenv(name, "", 1) unsets it there, where POSIX keeps it set to "": the tests only
// ever use "" to mean "not set".
#include <cstdlib>

#ifdef _WIN32
inline int setenv(const char* name, const char* value, int) { return _putenv_s(name, value); }
inline int unsetenv(const char* name) { return _putenv_s(name, ""); }
#endif
