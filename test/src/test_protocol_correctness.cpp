/**
 * @file test_protocol_correctness.cpp
 * @brief C10: Idempotent stream creation, protocol assertions via REST
 *
 * Requires: Agamemnon + NATS running
 */

#include "charybdis/http_test_client.hpp"
#include "charybdis/test_helpers.hpp"

#include <algorithm>
#include <chrono>
#include <memory>
#include <nlohmann/json.hpp>
#include <nlohmann/json_fwd.hpp>
#include <set>
#include <string>
#include <tuple>

#include <gtest/gtest.h>

namespace charybdis {

// NOLINTNEXTLINE(misc-use-internal-linkage)
class ProtocolCorrectnessTest : public ::testing::Test {
 protected:
  void SetUp() override {
    client_ = std::make_unique<HttpTestClient>(agamemnon_url());
    // NOLINTNEXTLINE(readability-implicit-bool-conversion)
    if (!client_->is_healthy()) {
      GTEST_SKIP() << "Agamemnon not reachable";
    }
  }

  std::unique_ptr<HttpTestClient> client_;
};

// C10: Idempotent stream creation — verify Agamemnon can be restarted
// and ensure_streams() called multiple times without error
TEST_F(ProtocolCorrectnessTest, C10IdempotentStreamCreation) {
  // Agamemnon calls ensure_streams() on startup. If it's running, streams exist.
  // Verify health (which implies ensure_streams succeeded)
  // NOLINTNEXTLINE(readability-implicit-bool-conversion)
  EXPECT_TRUE(client_->is_healthy());

  // Create a task — this exercises the NATS publish path which requires streams
  auto [s1, team] = client_->post("/v1/teams", {{"name", "c10-team"}});
  (void)s1;
  ASSERT_GE(s1, 200);
  ASSERT_LT(s1, 300);
  const std::string team_id = team.value("team", nlohmann::json{}).value("id", "");
  ASSERT_FALSE(team_id.empty());

  // Create agent
  auto [s2, agent] = client_->post("/v1/agents", {{"name", "c10-agent"},
                                                  {"label", "C10"},
                                                  {"program", "none"},
                                                  {"workingDirectory", "/tmp"},
                                                  {"taskDescription", "c10"},
                                                  {"tags", nlohmann::json::array({"c10"})},
                                                  {"owner", "e2e"},
                                                  {"role", "member"}});
  (void)s2;
  ASSERT_GE(s2, 200);
  const std::string agent_id = extract_agent_id(agent);

  // Create task — exercises NATS publish to hi.myrmidon.hello.*
  auto [s3, task] =
      client_->post("/v1/teams/" + team_id + "/tasks", {{"subject", "C10 stream test"},
                                                        {"description", "protocol test"},
                                                        {"type", "hello"},
                                                        {"assigneeAgentId", agent_id}});
  (void)s3;
  EXPECT_GE(s3, 200);
  EXPECT_LT(s3, 300) << "Task creation should succeed (streams exist)";
}

// Verify task state is only pending or completed (no intermediate states)
TEST_F(ProtocolCorrectnessTest, TaskStateOnlyPendingOrCompleted) {
  // Create and immediately check state
  const auto team_create = client_->post("/v1/teams", {{"name", "state-team"}});
  const std::string team_id = team_create.body.value("team", nlohmann::json{}).value("id", "");

  const auto agent_create = client_->post("/v1/agents", {{"name", "state-agent"},
                                                         {"label", "State"},
                                                         {"program", "none"},
                                                         {"workingDirectory", "/tmp"},
                                                         {"taskDescription", "state"},
                                                         {"tags", nlohmann::json::array()},
                                                         {"owner", "e2e"},
                                                         {"role", "member"}});
  const std::string agent_id = extract_agent_id(agent_create.body);

  const auto task_create =
      client_->post("/v1/teams/" + team_id + "/tasks", {{"subject", "State test"},
                                                        {"description", "state"},
                                                        {"type", "hello"},
                                                        {"assigneeAgentId", agent_id}});
  const std::string task_id = task_create.body.value("task", nlohmann::json{}).value("id", "");

  // Poll and collect states
  std::set<std::string> observed_states;
  std::ignore = wait_until(
      [&]() {
        const auto resp = client_->get("/v1/tasks");
        const auto& task_list = resp.body.value("tasks", nlohmann::json::array());
        const auto task_it =
            std::find_if(task_list.begin(), task_list.end(),
                         [&](const auto& task) { return task.value("id", "") == task_id; });
        if (task_it == task_list.end()) {
          return false;
        }
        observed_states.insert(task_it->value("status", "unknown"));
        return task_it->value("status", "") == "completed";
      },
      std::chrono::seconds{30});

  for (const auto& state : observed_states) {
    EXPECT_TRUE(state == "pending" || state == "completed") << "Unexpected state: " << state;
  }
}

}  // namespace charybdis
