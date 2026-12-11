// Copyright 2026 The HRX Authors
// SPDX-License-Identifier: Apache-2.0

#include "mem_pool_backing.h"

#include <cstdlib>
#include <memory>
#include <vector>

#include "iree/base/target_platform.h"

#if defined(IREE_PLATFORM_LINUX)
#include <unistd.h>
#endif

#include "hrx_internal.h"
#include "iree/testing/gtest.h"
#include "iree/testing/status_matchers.h"

namespace {

class MemPoolBackingTest : public ::testing::Test {
 protected:
  void SetUp() override {
    hrx_runtime_t runtime = nullptr;
    IREE_ASSERT_OK(hrx_status_to_iree(
        hrx_runtime_create(nullptr, hrx_host_allocator_system(), &runtime)));
    const char* uri = std::getenv("HRX_TEST_DEVICE_URI");
    const hrx_device_create_params_t params = {.uri = uri ? uri : "task://"};
    hrx_status_t status = hrx_device_group_create(runtime, 1, &params, &group_);
    hrx_runtime_release(runtime);
    IREE_ASSERT_OK(hrx_status_to_iree(status));
    device_ = hrx_device_group_get_device(group_, 0);
  }

  void TearDown() override { hrx_device_group_release(group_); }

  // Owns the selected device and its runtime through pool cleanup.
  hrx_device_group_t group_ = nullptr;

  // Initialized runtime device owning all pools in each test.
  hrx_device_t device_ = nullptr;
};

TEST_F(MemPoolBackingTest, SignalsShareQualifiedBackingAndReuseIdleStorage) {
  const auto* family = iree_hal_queue_family(device_->dispatch_queue);
  const auto& operations = iree_hal_queue_family_spec(family)
                               ->zero_compute_atomic_capabilities.operations;
  iree_hal_pool_t* raw_pool = nullptr;
  const bool supports_signals =
      (operations.system_scope_32 & IREE_HAL_ATOMIC_OPERATION_FLAG_WAIT) &&
      (operations.system_scope_64 & IREE_HAL_ATOMIC_OPERATION_FLAG_WAIT);
  if (!supports_signals) {
    IREE_EXPECT_STATUS_IS(
        IREE_STATUS_UNAVAILABLE,
        hrx_mem_pool_backing_retain_signal_pool(device_, &raw_pool));
    EXPECT_EQ(raw_pool, nullptr);
    return;
  }
  IREE_ASSERT_OK(hrx_mem_pool_backing_retain_signal_pool(device_, &raw_pool));
  std::unique_ptr<iree_hal_pool_t, decltype(&iree_hal_pool_release)> pool(
      raw_pool, iree_hal_pool_release);
  EXPECT_EQ(pool.get(), device_->mem_pool_backing.signals);
  iree_hal_memory_scope_t scope;
  IREE_ASSERT_OK(iree_hal_device_group_resolve_memory_scope(
      device_->hal_device_group, {IREE_HAL_MEMORY_SITE_QUEUE, family}, &scope));
  const auto native =
      iree_hal_pool_query_zero_compute_atomic_operations(pool.get(), scope);
  const auto required = IREE_HAL_ATOMIC_OPERATION_FLAG_WAIT |
                        IREE_HAL_ATOMIC_OPERATION_FLAG_STORE;
  EXPECT_EQ(native.system_scope_32 & required, required);
  EXPECT_EQ(native.system_scope_64 & required, required);
  using HalBuffer =
      std::unique_ptr<iree_hal_buffer_t, decltype(&iree_hal_buffer_release)>;
  std::vector<HalBuffer> signals;
  for (size_t i = 0; i < 128; ++i) {
    iree_hal_buffer_t* buffer = nullptr;
    IREE_ASSERT_OK(iree_hal_pool_allocate_buffer(
        pool.get(), iree_hal_make_pool_reservation_request(8, 8),
        iree_infinite_timeout(), &buffer));
    signals.emplace_back(buffer, iree_hal_buffer_release);
    EXPECT_EQ(iree_hal_buffer_byte_length(buffer), 8u);
    EXPECT_EQ(iree_hal_buffer_memory_view(buffer).backing,
              iree_hal_buffer_memory_view(signals.front().get()).backing);
  }
  const auto* backing =
      iree_hal_buffer_memory_view(signals.front().get()).backing;
  iree_hal_pool_stats_t stats = {};
  iree_hal_pool_query_stats(pool.get(), &stats);
  EXPECT_EQ(stats.bytes_reserved, 128u * 8u);
  signals.clear();
  iree_hal_pool_trim(pool.get(), IREE_HAL_POOL_TRIM_FLAG_EXCESS, 0);
  iree_hal_buffer_t* reused = nullptr;
  IREE_ASSERT_OK(iree_hal_pool_allocate_buffer(
      pool.get(), iree_hal_make_pool_reservation_request(8, 8),
      iree_infinite_timeout(), &reused));
  HalBuffer signal(reused, iree_hal_buffer_release);
  EXPECT_EQ(iree_hal_buffer_memory_view(signal.get()).backing, backing);
}

TEST_F(MemPoolBackingTest, SharingExportAllocationExportsDmaBufOnGpu) {
#if !defined(IREE_PLATFORM_LINUX)
  GTEST_SKIP() << "DMA-BUF export is Linux-only";
#else
  hrx_accelerator_type_t type = HRX_ACCELERATOR_CPU;
  IREE_ASSERT_OK(hrx_status_to_iree(
      hrx_device_get_type(device_, &type)));
  hrx_buffer_t buffer = nullptr;
  const hrx_buffer_params_t params = {
      HRX_MEMORY_TYPE_DEVICE_LOCAL,
      HRX_MEMORY_ACCESS_ALL,
      HRX_BUFFER_USAGE_DEFAULT | HRX_BUFFER_USAGE_SHARING_EXPORT,
  };
  IREE_ASSERT_OK(hrx_status_to_iree(
      hrx_allocator_allocate_buffer(hrx_device_allocator(device_), params,
                                    4096, &buffer)));
  int descriptor = -1;
  uint64_t offset = 0;
  const hrx_status_t status =
      hrx_buffer_export_dmabuf(buffer, &descriptor, &offset);
  if (type == HRX_ACCELERATOR_GPU) {
    IREE_ASSERT_OK(hrx_status_to_iree(status));
    EXPECT_GE(descriptor, 0);
    const off_t exported_bytes = lseek(descriptor, 0, SEEK_END);
    EXPECT_GT(exported_bytes, 0);
    EXPECT_LE(offset + 4096u, uint64_t(exported_bytes));
    EXPECT_EQ(close(descriptor), 0);
  } else {
    // A CPU source does not advertise the DMA-BUF class, so the export refuses
    // instead of guessing and the outputs stay untouched.
    EXPECT_EQ(hrx_status_code(status), HRX_STATUS_UNAVAILABLE);
    hrx_status_ignore(status);
    EXPECT_EQ(descriptor, -1);
    EXPECT_EQ(offset, 0u);
  }
  hrx_buffer_release(buffer);
#endif
}

}  // namespace
