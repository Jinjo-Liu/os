#include "common/i_sync_engine.h"

namespace pottery {

std::unique_ptr<ISyncEngine> createSyncEngine(SyncMode mode) {
    switch (mode) {
        case SyncMode::WinSemaphore:
            return createWinSemaphoreEngine();
        case SyncMode::AndSemaphoreSet:
            return createAndSemaphoreSetEngine();
        case SyncMode::Monitor:
            return createMonitorEngine();
        case SyncMode::LockFreeRing:
            return createLockFreeRingEngine();
        default:
            return createWinSemaphoreEngine();
    }
}

} // namespace pottery
