#pragma once

#include <chrono>
#include <cstddef>

namespace xrpl {

constexpr std::chrono::seconds kFullBelowExpiration = std::chrono::minutes{10};

constexpr std::size_t kMaxPoppedTransactions = 10;

}  // namespace xrpl
