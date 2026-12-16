/**
 * @file test_chaos_api.cpp
 * @brief E01-E04: Chaos fault injection API CRUD lifecycle via Agamemnon REST
 *
 * Requires: Agamemnon running at AGAMEMNON_URL (default http://localhost:8080)
 */

#include "charybdis/chaos_audit.hpp"
#include "charybdis/http_test_client.hpp"
#include "charybdis/safe_chaos.hpp"
#include "charybdis/test_helpers.hpp"

#include <algorithm>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <string>
#include <tuple>

#include <gtest/gtest.h>

namespace charybdis {

// NOLINTNEXTLINE(misc-use-internal-linkage)
class ChaosApiTest : public ::testing::Test {
 protected:
  void SetUp() override {
    // issue #80: kill-fault injection requires a retry budget — the
    // default policy returns status==0 on the first post-kill request.
    client_ = std::make_unique<HttpTestClient>(agamemnon_url(), kChaosResilientPolicy);
    audit_ = std::make_unique<ChaosAuditLog>();
    // NOLINTNEXTLINE(readability-implicit-bool-conversion)
    if (!client_->is_healthy()) {
      GTEST_SKIP() << "Agamemnon not reachable at " << agamemnon_url();
    }
  }

  // Issue #44: helpers that wrap the chaos verbs with audit emission so every
  // injection event leaves a persistent record regardless of test outcome.
  HttpTestClient::Response inject(const std::string& fault_type) {
    auto response = client_->post("/v1/chaos/" + fault_type);
    audit_->log_inject(fault_type, agamemnon_url(), response.status, response.body);
    return response;
  }

  HttpTestClient::Response remove_fault(const std::string& fault_type,
                                        const std::string& fault_id) {
    auto response = client_->del("/v1/chaos/" + fault_id);
    audit_->log_remove(fault_type, fault_id, agamemnon_url(), response.status, response.body);
    return response;
  }

  // NOLINTNEXTLINE(readability-convert-member-functions-to-static)
  bool fault_in_list(const std::string& fault_id) {
    auto [list_status, list_body] = client_->get("/v1/chaos");
    (void)list_status;
    if (list_status != 200) {
      return false;
    }
    const auto faults = list_body.value("faults", nlohmann::json::array());
    return std::any_of(faults.begin(), faults.end(), [&fault_id](const auto& fault) {
      return fault.value("id", "") == fault_id;
    });
  }

  std::unique_ptr<HttpTestClient> client_;
  std::unique_ptr<ChaosAuditLog> audit_;
};

// E01: Inject network-partition fault
TEST_F(ChaosApiTest, E01InjectNetworkPartition) {
  auto [status, body] = inject("network-partition");
  ASSERT_GE(status, 200);
  ASSERT_LT(status, 300);
  ASSERT_TRUE(body.contains("id"));
  ASSERT_EQ(body.value("type", ""), "network-partition");
  ASSERT_TRUE(body.value("active", false));

  // NOLINTNEXTLINE(bugprone-unused-local-non-trivial-variable)
  const std::string fault_id = body.value("id", "");
  // NOLINTNEXTLINE(readability-implicit-bool-conversion)
  EXPECT_TRUE(fault_in_list(fault_id)) << "Fault not found in GET /v1/chaos";

  std::ignore = remove_fault("network-partition", fault_id);
}

// E02: Inject latency fault
TEST_F(ChaosApiTest, E02InjectLatency) {
  auto [status, body] = inject("latency");
  ASSERT_GE(status, 200);
  ASSERT_LT(status, 300);
  EXPECT_EQ(body.value("type", ""), "latency");

  std::ignore = remove_fault("latency", body.value("id", ""));
}

// E03: Inject kill fault
TEST_F(ChaosApiTest, E03InjectKill) {
  auto [status, body] = inject("kill");
  ASSERT_GE(status, 200);
  ASSERT_LT(status, 300);
  EXPECT_EQ(body.value("type", ""), "kill");

  std::ignore = remove_fault("kill", body.value("id", ""));
}

// E04: Remove fault
//
// Issue #179: the queue-starve injection goes through the subject-filter
// guard, so a non-test subject would fail fast before reaching Agamemnon.
TEST_F(ChaosApiTest, E04RemoveFault) {
  const auto body = safe_inject_queue_starve(*client_, *audit_, "hi.test.queue-starve.e04");
  ASSERT_TRUE(body.contains("id")) << "Fault response missing 'id' field";
  const std::string fault_id = body.value("id", "");
  ASSERT_FALSE(fault_id.empty());

  auto [del_status, del_body] = remove_fault("queue-starve", fault_id);
  EXPECT_GE(del_status, 200);
  EXPECT_LT(del_status, 300);

  const auto listing = client_->get("/v1/chaos");
  const auto faults = listing.body.value("faults", nlohmann::json::array());
  for (const auto& fault : faults) {
    EXPECT_NE(fault.value("id", ""), fault_id) << "Fault should have been removed";
  }
}

}  // namespace charybdis
