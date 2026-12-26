#include "common/i_scheduler.h"
#include "common/i_storage.h"
#include "common/i_sync_engine.h"
#include <iostream>

// TODO(刘阳): 按 docs/接口文档与任务说明.md 5.1 节编写 4 组自动化对比实验
int main() {
    pottery::SimConfig cfg;
    std::cout << "pottery_exp skeleton ready. Theoretical max TPS = "
              << pottery::computeTheoreticalMaxTps(cfg) << "\n";
    return 0;
}
