#include <memory>
#include <string>
#include <utility>

#include "converter/jasmine/jasmine_engine.h"
#include "engine/mock_data_engine_factory.h"
#include "protocol/commands.pb.h"
#include "session/session_handler.h"
#include "session/session_handler_test_util.h"
#include "session/session_handler_tool.h"
#include "testing/gunit.h"

namespace mozc::session {
namespace {

class JasmineStartupTest : public testing::SessionHandlerTestBase {
 protected:
  void SetUp() override {
    testing::SessionHandlerTestBase::SetUp();
    jasmine_engine_ = std::make_unique<jasmine::JasmineEngine>();
    jasmine_engine_->DisableForTesting();
    jasmine::JasmineEngine::SetDefaultForTesting(jasmine_engine_.get());
  }

  void TearDown() override {
    jasmine::JasmineEngine::SetDefaultForTesting(nullptr);
    jasmine_engine_.reset();
    testing::SessionHandlerTestBase::TearDown();
  }

  std::unique_ptr<jasmine::JasmineEngine> jasmine_engine_;
};

TEST_F(JasmineStartupTest, TypeConvertSelectAndCommitWhileLoadIsPending) {
  auto* jasmine_engine = jasmine::JasmineEngine::Default();
  // Hold the real load task until after commit. No timing assumption or large
  // installed model is needed to exercise the fallback through SessionHandler.
  auto load = jasmine_engine->PrepareBackgroundLoad();
  ASSERT_TRUE(load);
  auto engine = MockDataEngineFactory::Create();
  ASSERT_TRUE(engine.ok()) << engine.status();
  SessionHandlerInterpreter ime(*std::move(engine));
  ASSERT_TRUE(ime.Eval({"SEND_KEY", "ON"}).ok());
  ASSERT_TRUE(ime.Eval({"SEND_KEY", "a"}).ok());
  ASSERT_EQ(ime.LastOutput().preedit().segment_size(), 1);
  EXPECT_EQ(ime.LastOutput().preedit().segment(0).value(), "あ");
  EXPECT_GT(ime.LastOutput().all_candidate_words().candidates_size(), 0);

  ASSERT_TRUE(ime.Eval({"SEND_KEY", "Space"}).ok());
  ASSERT_TRUE(ime.Eval({"SEND_KEY", "Space"}).ok());
  ASSERT_EQ(ime.LastOutput().preedit().segment_size(), 1);
  const std::string selected = ime.LastOutput().preedit().segment(0).value();
  ASSERT_FALSE(selected.empty());
  ASSERT_TRUE(ime.Eval({"SEND_KEY", "Enter"}).ok());
  EXPECT_EQ(ime.LastOutput().result().value(), selected);
  EXPECT_FALSE(jasmine_engine->IsAvailable());

  // The test target disables Jasmine. A failed/disabled load is terminal and
  // the next composition must still work.
  std::move(load)();
  ASSERT_TRUE(ime.Eval({"SEND_KEY", "a"}).ok());
  ASSERT_TRUE(ime.Eval({"SEND_KEY", "Space"}).ok());
  ASSERT_EQ(ime.LastOutput().preedit().segment_size(), 1);
  EXPECT_FALSE(jasmine_engine->IsAvailable());
  EXPECT_FALSE(jasmine_engine->PrepareBackgroundLoad());
}

TEST_F(JasmineStartupTest, ShutdownCompletesAndCancelsPendingBackgroundLoad) {
  auto* jasmine_engine = jasmine::JasmineEngine::Default();
  auto load = jasmine_engine->PrepareBackgroundLoad();
  ASSERT_TRUE(load);

  auto engine = MockDataEngineFactory::Create();
  ASSERT_TRUE(engine.ok()) << engine.status();
  SessionHandler handler(*std::move(engine));

  commands::Command shutdown;
  shutdown.mutable_input()->set_type(commands::Input::SHUTDOWN);
  EXPECT_FALSE(handler.EvalCommand(&shutdown));

  jasmine_engine->CancelBackgroundLoad();
  std::move(load)();
  jasmine_engine->ActivateIfPrepared();
  EXPECT_FALSE(jasmine_engine->IsAvailable());
  EXPECT_FALSE(jasmine_engine->PrepareBackgroundLoad());
}

}  // namespace
}  // namespace mozc::session
