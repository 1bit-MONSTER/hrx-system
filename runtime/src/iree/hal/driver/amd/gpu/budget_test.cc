// Copyright 2026 The IREE Authors
//
// Licensed under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "iree/hal/driver/amd/gpu/device.h"

#include <cstdlib>
#include <string>

#include "iree/testing/gtest.h"

namespace {

// The publication budget is the one driver option whose default an operator has to be able to reason about: a
// gate run and a plain llama-bench must not disagree about it (engine#4091), and an experiment must still be able
// to move it without a rebuild.
class BudgetTest : public ::testing::Test {
 protected:
  void SetUp() override {
    const char* previous = getenv("HRX_CODE_PUBLICATION_TIMEOUT_MS");
    had_previous_ = previous != nullptr;
    if (had_previous_) previous_ = previous;
    unsetenv("HRX_CODE_PUBLICATION_TIMEOUT_MS");
  }
  void TearDown() override {
    if (had_previous_) {
      setenv("HRX_CODE_PUBLICATION_TIMEOUT_MS", previous_.c_str(), 1);
    } else {
      unsetenv("HRX_CODE_PUBLICATION_TIMEOUT_MS");
    }
  }
  static uint32_t budget() {
    iree_hal_amd_gpu_device_options_t options;
    iree_hal_amd_gpu_device_options_initialize(&options);
    return options.code_publication_timeout_ms;
  }
  bool had_previous_ = false;
  std::string previous_;
};

TEST_F(BudgetTest, DefaultIsTenMinutes) {
  // 600 s: the measured cost of a cold publication on gfx1151 under load, not a round number (engine#4091).
  EXPECT_EQ(600000u, budget());
}

TEST_F(BudgetTest, EnvironmentOverridesTheDefault) {
  setenv("HRX_CODE_PUBLICATION_TIMEOUT_MS", "120000", 1);
  EXPECT_EQ(120000u, budget());
}

TEST_F(BudgetTest, AzeroOrAnUnparsableValueIsIgnored) {
  setenv("HRX_CODE_PUBLICATION_TIMEOUT_MS", "0", 1);
  EXPECT_EQ(600000u, budget());
  setenv("HRX_CODE_PUBLICATION_TIMEOUT_MS", "   ", 1);
  EXPECT_EQ(600000u, budget());
  setenv("HRX_CODE_PUBLICATION_TIMEOUT_MS", "banana", 1);
  EXPECT_EQ(600000u, budget());
}

TEST_F(BudgetTest, AboveTheCapIsIgnored) {
  setenv("HRX_CODE_PUBLICATION_TIMEOUT_MS", "3600001", 1);
  EXPECT_EQ(600000u, budget());
  setenv("HRX_CODE_PUBLICATION_TIMEOUT_MS", "3600000", 1);
  EXPECT_EQ(3600000u, budget());
}

}  // namespace
