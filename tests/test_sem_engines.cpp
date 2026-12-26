#include "common/i_sync_engine.h"
#include <iostream>

// TODO(宋宸宇): 补充 WinSemaphoreEngine 与 AndSemaphoreSetEngine 自测
int main() {
    auto e1 = pottery::createSyncEngine(pottery::SyncMode::WinSemaphore);
    auto e2 = pottery::createSyncEngine(pottery::SyncMode::AndSemaphoreSet);
    std::cout << "[test_sem_engines] skeleton OK: " << e1->name() << " / " << e2->name() << "\n";
    return 0;
}
