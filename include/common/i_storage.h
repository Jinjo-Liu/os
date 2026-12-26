#pragma once

#include "types.h"
#include "event_recorder.h"
#include <memory>
#include <string>
#include <vector>

namespace pottery {

SimSummary computeSummary(const SimConfig &cfg,
                          const RuntimeSnapshot &final_snap,
                          const EventRecorder &recorder);

class IStorage {
public:
    virtual ~IStorage() = default;

    virtual void setStorageFile(const std::string &file_path) = 0;
    virtual bool saveRecord(ExperimentRecord &record, std::string &err_msg) = 0;
    virtual std::vector<ExperimentRecord> loadAllRecords(std::string &err_msg) const = 0;
    virtual std::vector<ExperimentRecord> queryRecords(const std::string &keyword,
                                                       int filter_sync_mode = -1) const = 0;
    virtual bool deleteRecord(const std::string &record_id, std::string &err_msg) = 0;
    virtual bool exportCsv(const std::vector<ExperimentRecord> &records,
                           const std::string &csv_path,
                           std::string &err_msg) const = 0;
};

std::unique_ptr<IStorage> createStorage(const std::string &file_path = "./data/experiments.json");

} // namespace pottery
