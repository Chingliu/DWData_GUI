// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu

#include "channel_preview_store.h"

#include <utility>

namespace dva {
namespace app {

void ChannelPreviewStore::store(ChannelPreviewData data)
{
    std::lock_guard<std::mutex> lock(mu_);
    data.generation = data_.generation + 1;
    data_ = std::move(data);
}

ChannelPreviewData ChannelPreviewStore::load() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return data_;
}

std::uint64_t ChannelPreviewStore::generation() const
{
    std::lock_guard<std::mutex> lock(mu_);
    return data_.generation;
}

} // namespace app
} // namespace dva
