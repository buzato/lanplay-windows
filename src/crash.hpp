#pragma once
// When LANPlay dies, write why to the log: the exception, where (module + offset, which the Mac
// turns into a function and line with the build's symbols kept in symbols/<build>/), and the call
// stack; plus crash.dmp next to the log. Also catches std::terminate (an uncaught C++ exception).
#include <cstdio>
#include <string>

void installCrashHandler(FILE **log, const std::string &folder);
