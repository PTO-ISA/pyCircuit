// SPDX-License-Identifier: BSD-3-Clause
#include "gfsim/WorkExecutor.h"

// Keep the executor's inline TLS private to this test image.
#ifdef _WIN32
#define PYC_TEST_POOL_EXPORT __declspec(dllexport)
#else
#define PYC_TEST_POOL_EXPORT __attribute__((visibility("default")))
#endif

extern "C" PYC_TEST_POOL_EXPORT gfsim::WorkExecutor *makeBorrowedExecutor() {
  return new gfsim::WorkExecutor(2);
}

extern "C" PYC_TEST_POOL_EXPORT void
destroyBorrowedExecutor(gfsim::WorkExecutor *pool) {
  delete pool;
}

extern "C" PYC_TEST_POOL_EXPORT void
runBorrowedExecutor(gfsim::WorkExecutor *pool, const gfsim::WorkItem *task) {
  pool->run(std::span(task, 1));
}
