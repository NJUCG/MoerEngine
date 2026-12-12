#include "taskgraph/TaskSystem.h"

namespace Moer {

void TaskSystem::Init() {
    TaskGraph::Init();
}

void TaskSystem::ShutDown() {
    TaskGraph::Shutdown();
}

} // namespace Moer
