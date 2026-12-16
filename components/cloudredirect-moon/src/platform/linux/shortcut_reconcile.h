#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace CloudStorage { struct CloudAppState; }
namespace CloudIntercept { struct UploadBatchState; }

namespace ShortcutReconcile {

// Missing names count only across two verified observations of one play session.
void ObserveLaunch(uint32_t account, uint32_t app, const CloudStorage::CloudAppState& state);
void Forget(uint32_t app);
std::vector<std::string> Missing(const CloudIntercept::UploadBatchState& batch,
                                 const CloudStorage::CloudAppState& proposed);

} // namespace ShortcutReconcile
