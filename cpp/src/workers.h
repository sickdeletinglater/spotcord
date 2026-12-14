#pragma once

#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

namespace spotcord {
namespace workers {

void spawn(std::thread thread);
void joinAll();
bool cancelled();

} // namespace workers
} // namespace spotcord
