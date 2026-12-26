#include "common/i_storage.h"
#include "common/i_sync_engine.h"
#include <iostream>

// TODO(王梓航): 补充 MonitorEngine、LockFreeRingEngine、computeSummary 与 JSON 存取自测
int main() {
    auto e3 = pottery::createSyncEngine(pottery::SyncMode::Monitor);
    auto e4 = pottery::createSyncEngine(pottery::SyncMode::LockFreeRing);
    auto st = pottery::createStorage();
    std::cout << "[test_monitor_lockfree] skeleton OK: " << e3->name() << " / " << e4->name() << "\n";
    return 0;
}
