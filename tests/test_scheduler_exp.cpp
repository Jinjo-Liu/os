#include "common/i_scheduler.h"
#include <iostream>

// TODO(刘阳): 补充调度器并发压测、防饥饿与三种入窑策略自测
int main() {
    pottery::SimConfig cfg;
    std::string err;
    if (!cfg.validate(err)) {
        std::cerr << "Config invalid: " << err << "\n";
        return 1;
    }
    std::cout << "[test_scheduler_exp] skeleton OK, max TPS = "
              << pottery::computeTheoreticalMaxTps(cfg) << "\n";
    return 0;
}
