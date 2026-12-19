// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

#include "agentflow/workflow/workflow_loader.h"

#include <functional>
#include <map>
#include <string>
#include <string_view>

#include <gtest/gtest.h>
#include "absl/strings/escaping.h"
#include "absl/strings/match.h"
#include <asio/io_context.hpp>
#include <google/protobuf/descriptor.h>
#include <google/protobuf/descriptor.pb.h>
#include <nlohmann/json.hpp>

#include <openssl/base64.h>
#include <openssl/digest.h>
#include <openssl/hmac.h>

#include "agentflow/core/state.h"
#include "agentflow/tools/tool_registry.h"
#include "test_messages.pb.h"

namespace agentflow::workflow {
namespace {

// Local copy of the loader's HMAC helper so the AcceptValidSignature test
// can compute the expected signature exactly the way Load() will.
std::string HmacSha256Base64(std::string_view key, std::string_view data) {
  uint8_t mac[EVP_MAX_MD_SIZE];
  unsigned int mac_len = 0;
  HMAC(EVP_sha256(),
       key.data(), key.size(),
       reinterpret_cast<const uint8_t*>(data.data()), data.size(),
       mac, &mac_len);
  std::string out;
  out.resize(((mac_len + 2) / 3) * 4 + 1);
  int written = EVP_EncodeBlock(
      reinterpret_cast<uint8_t*>(out.data()), mac, mac_len);
  out.resize(static_cast<size_t>(written));
  return out;
}

constexpr char kMinimalJson[] = R"({
  "schema_version": 1,
  "name": "test_wf",
  "version": "v1",
  "state": {
    "kind": "dynamic_json",
    "fields": { "user_query": {"type":"string"} }
  },
  "agents": {
    "chat": {
      "system_prompt": "be brief",
      "model": {"max_output_tokens": 128, "constrained_tool_calls": false},
      "tools": []
    }
  },
  "main": "chat"
})";

TEST(WorkflowLoaderTest, LoadMinimalJson) {
  asio::io_context io;
  ToolRegistry host_tools(io);
  auto wf_or = WorkflowLoader::Load(kMinimalJson, host_tools);
  ASSERT_TRUE(wf_or.ok()) << wf_or.status();
  EXPECT_EQ((*wf_or)->name(), "test_wf");
  EXPECT_EQ((*wf_or)->version(), "v1");
}

TEST(WorkflowLoaderTest, RejectMissingMain) {
  std::string bad = R"({
    "schema_version": 1,
    "name": "x", "version": "v1",
    "state": {"kind":"dynamic_json","fields":{}},
    "agents": {"a": {"system_prompt":"", "model":{}, "tools":[]}},
    "main": "ghost"
  })";
  asio::io_context io;
  ToolRegistry host_tools(io);
  auto wf_or = WorkflowLoader::Load(bad, host_tools);
  EXPECT_FALSE(wf_or.ok());
  EXPECT_TRUE(absl::StrContains(wf_or.status().message(), "main") ||
              absl::StrContains(wf_or.status().message(), "ghost"));
}

TEST(WorkflowLoaderTest, RejectUnknownToolReference) {
  std::string bad = R"({
    "schema_version": 1,
    "name":"x","version":"v1",
    "state":{"kind":"dynamic_json","fields":{}},
    "agents":{"a":{"system_prompt":"","model":{},"tools":["does_not_exist"]}},
    "main":"a"
  })";
  asio::io_context io;
  ToolRegistry host_tools(io);
  auto wf_or = WorkflowLoader::Load(bad, host_tools);
  EXPECT_FALSE(wf_or.ok());
  EXPECT_TRUE(absl::StrContains(wf_or.status().message(), "does_not_exist"));
}

TEST(WorkflowLoaderTest, RejectFutureSchemaVersion) {
  std::string bad = R"({
    "schema_version": 999,
    "name":"x","version":"v1",
    "state":{"kind":"dynamic_json","fields":{}},
    "agents":{"a":{"system_prompt":"","model":{},"tools":[]}},
    "main":"a"
  })";
  asio::io_context io;
  ToolRegistry host_tools(io);
  EXPECT_FALSE(WorkflowLoader::Load(bad, host_tools).ok());
}

TEST(WorkflowLoaderTest, RejectMalformedJson) {
  asio::io_context io;
  ToolRegistry host_tools(io);
  EXPECT_FALSE(WorkflowLoader::Load("{not json", host_tools).ok());
}

TEST(WorkflowLoaderTest, RejectDelegatesParallelBecauseItNeedsNoDeclaration) {
  // `parallel` used to validate here and then be ignored by every consumer,
  // so a workflow asking for parallel delegation silently ran sequentially.
  // Rejecting is the point: an author who sets it must find out at load time.
  std::string spec = R"({
    "schema_version": 1,
    "name":"x","version":"v1",
    "state":{"kind":"dynamic_json","fields":{"user_query":{"type":"string"}}},
    "agents":{
      "a":{"system_prompt":"","model":{},"tools":[],
           "delegates":{"agents":["b"],"max_depth":2,"parallel":true}},
      "b":{"system_prompt":"","model":{},"tools":[]}
    },
    "main":"a"
  })";
  asio::io_context io;
  ToolRegistry host_tools(io);
  auto wf_or = WorkflowLoader::Load(spec, host_tools);
  EXPECT_FALSE(wf_or.ok());
  EXPECT_TRUE(absl::StrContains(wf_or.status().message(), "parallel"));
  // The message must tell the author what is actually true: parallelism is
  // the default and needs no declaration at all.
  EXPECT_TRUE(
      absl::StrContains(wf_or.status().message(), "default behaviour"));
}

TEST(WorkflowLoaderTest, RejectDelegatesParallelEvenWhenSetToFalse) {
  // "parallel": false happens to match real behaviour, but accepting it would
  // leave the key looking supported and invite someone to flip it to true.
  std::string spec = R"({
    "schema_version": 1,
    "name":"x","version":"v1",
    "state":{"kind":"dynamic_json","fields":{"user_query":{"type":"string"}}},
    "agents":{
      "a":{"system_prompt":"","model":{},"tools":[],
           "delegates":{"agents":["b"],"max_depth":2,"parallel":false}},
      "b":{"system_prompt":"","model":{},"tools":[]}
    },
    "main":"a"
  })";
  asio::io_context io;
  ToolRegistry host_tools(io);
  auto wf_or = WorkflowLoader::Load(spec, host_tools);
  EXPECT_FALSE(wf_or.ok());
  EXPECT_TRUE(absl::StrContains(wf_or.status().message(), "parallel"));
}

TEST(WorkflowLoaderTest, RejectTemplateReferencingUnknownStateField) {
  std::string bad = R"({
    "schema_version": 1,
    "name":"x","version":"v1",
    "state":{"kind":"dynamic_json","fields":{"only_field":{"type":"string"}}},
    "agents":{
      "a":{"system_prompt":"","model":{},"tools":[],
           "delegates":{"agents":["b"],"max_depth":2,
                         "input_template":{"u":"{{state.does_not_exist}}"}}},
      "b":{"system_prompt":"","model":{},"tools":[]}
    },
    "main":"a"
  })";
  asio::io_context io;
  ToolRegistry host_tools(io);
  auto wf_or = WorkflowLoader::Load(bad, host_tools);
  EXPECT_FALSE(wf_or.ok());
  EXPECT_TRUE(absl::StrContains(wf_or.status().message(), "does_not_exist"));
}

TEST(WorkflowLoaderTest, RequireSignedRejectsUnsigned) {
  asio::io_context io;
  ToolRegistry host_tools(io);
  WorkflowLoader::Options opts;
  opts.require_signed = true;
  auto wf_or = WorkflowLoader::Load(kMinimalJson, host_tools, opts);
  EXPECT_FALSE(wf_or.ok());
  EXPECT_TRUE(absl::StrContains(wf_or.status().message(), "signature"));
}

TEST(WorkflowLoaderTest, AcceptValidSignature) {
  // Minimal spec; we compute the canonical form, sign it, embed the b64 sig,
  // then load with a KeyResolver that returns the same key. Avoids the
  // brittleness of a hand-precomputed HMAC literal.
  //
  // CanonicalForm strips the "signing" block, so we compute against the
  // unsigned skeleton, then splice "signing" back in.
  std::string skeleton = R"({
    "schema_version":1,"name":"x","version":"v1",
    "state":{"kind":"dynamic_json","fields":{}},
    "agents":{"a":{"system_prompt":"","model":{},"tools":[]}},
    "main":"a"
  })";
  nlohmann::ordered_json parsed = nlohmann::ordered_json::parse(skeleton);
  // Canonical form (sorted keys, no whitespace, signing stripped):
  std::function<nlohmann::json(const nlohmann::ordered_json&,bool)> canon =
      [&](const nlohmann::ordered_json& v, bool root)->nlohmann::json{
    if (v.is_object()) {
      std::map<std::string,nlohmann::json> s;
      for (auto it=v.begin(); it!=v.end(); ++it){
        if (root && it.key()=="signing") continue;
        s[it.key()] = canon(it.value(), false);
      }
      nlohmann::json o = nlohmann::json::object();
      for (auto& [k,val]:s) o[k]=std::move(val);
      return o;
    }
    if (v.is_array()) {
      nlohmann::json o = nlohmann::json::array();
      for (const auto& el : v) o.push_back(canon(el,false));
      return o;
    }
    return v;
  };
  std::string canonical = canon(parsed, true).dump();
  std::string sig = HmacSha256Base64("supersecret", canonical);

  nlohmann::ordered_json signed_json = parsed;
  nlohmann::ordered_json sblock;
  sblock["algo"] = "HMAC-SHA256";
  sblock["key_id"] = "k";
  sblock["signature"] = sig;
  signed_json["signing"] = sblock;

  class FixedResolver : public KeyResolver {
   public:
    absl::StatusOr<std::string> Resolve(std::string_view) override {
      return std::string("supersecret");
    }
  } resolver;

  asio::io_context io;
  ToolRegistry host_tools(io);
  WorkflowLoader::Options opts;
  opts.key_resolver = &resolver;
  auto wf_or = WorkflowLoader::Load(signed_json.dump(), host_tools, opts);
  EXPECT_TRUE(wf_or.ok()) << wf_or.status();
}

TEST(WorkflowLoaderTest, BadSignatureRejected) {
  nlohmann::ordered_json j = nlohmann::ordered_json::parse(R"({
    "schema_version":1,"name":"x","version":"v1",
    "state":{"kind":"dynamic_json","fields":{}},
    "agents":{"a":{"system_prompt":"","model":{},"tools":[]}},
    "main":"a",
    "signing":{"algo":"HMAC-SHA256","key_id":"k","signature":"AAAA"}
  })");
  class FixedResolver : public KeyResolver {
   public:
    absl::StatusOr<std::string> Resolve(std::string_view) override {
      return std::string("supersecret");
    }
  } resolver;
  asio::io_context io;
  ToolRegistry host_tools(io);
  WorkflowLoader::Options opts;
  opts.key_resolver = &resolver;
  auto wf_or = WorkflowLoader::Load(j.dump(), host_tools, opts);
  EXPECT_FALSE(wf_or.ok());
  EXPECT_TRUE(absl::StrContains(wf_or.status().message(), "signature"));
}

// ---- Tier-3 (proto_dynamic) -------------------------------------------------

TEST(WorkflowLoaderTest, Tier3LoadsAndProducesProtoDynamicState) {
  google::protobuf::FileDescriptorProto fdp;
  agentflow::test::TestState::descriptor()->file()->CopyTo(&fdp);
  google::protobuf::FileDescriptorSet fds;
  *fds.add_file() = fdp;
  std::string desc_bytes;
  fds.SerializeToString(&desc_bytes);
  std::string b64;
  absl::Base64Escape(desc_bytes, &b64);

  std::string json = std::string(R"({
    "schema_version":1,"name":"x","version":"v1",
    "state":{"kind":"proto_dynamic",
              "message_type":"agentflow.test.TestState",
              "descriptor_set_b64":")") + b64 + std::string(R"("},
    "agents":{"a":{"system_prompt":"","model":{},"tools":[]}},
    "main":"a"
  })");
  asio::io_context io;
  ToolRegistry host_tools(io);
  auto wf_or = WorkflowLoader::Load(json, host_tools);
  ASSERT_TRUE(wf_or.ok()) << wf_or.status();
  ::agentflow::State s = (*wf_or)->NewEmptyState();
  EXPECT_EQ(s.kind(), ::agentflow::State::Kind::ProtoDynamic);
}

TEST(WorkflowLoaderTest, Tier3RejectsMissingDescriptorSet) {
  std::string json = R"({
    "schema_version":1,"name":"x","version":"v1",
    "state":{"kind":"proto_dynamic","message_type":"agentflow.test.TestState"},
    "agents":{"a":{"system_prompt":"","model":{},"tools":[]}},
    "main":"a"
  })";
  asio::io_context io;
  ToolRegistry host_tools(io);
  auto wf_or = WorkflowLoader::Load(json, host_tools);
  EXPECT_FALSE(wf_or.ok());
}

TEST(WorkflowLoaderTest, Tier3RejectsBadDescriptorSet) {
  std::string json = R"({
    "schema_version":1,"name":"x","version":"v1",
    "state":{"kind":"proto_dynamic","message_type":"agentflow.test.TestState",
              "descriptor_set_b64":"!!!not_base64!!!"},
    "agents":{"a":{"system_prompt":"","model":{},"tools":[]}},
    "main":"a"
  })";
  asio::io_context io;
  ToolRegistry host_tools(io);
  auto wf_or = WorkflowLoader::Load(json, host_tools);
  EXPECT_FALSE(wf_or.ok());
}

// One delegating agent a -> b, with `extra` spliced into a's delegates so
// each rejection test can vary exactly one key.
std::string ForkSpec(const std::string& extra) {
  return std::string(R"({
    "schema_version":1,"name":"x","version":"v1",
    "state":{"kind":"dynamic_json","fields":{}},
    "agents":{
      "a":{"system_prompt":"","model":{},"tools":[],
           "delegates":{"agents":["b"],"max_depth":2)") +
         extra + R"(}},
      "b":{"system_prompt":"","model":{},"tools":[]}
    },
    "main":"a"
  })";
}

TEST(WorkflowLoaderTest, ParsesForkDelegationConfig) {
  std::string spec = R"({
    "schema_version":1,"name":"x","version":"v1",
    "state":{"kind":"dynamic_json","fields":{}},
    "agents":{
      "a":{"system_prompt":"","model":{},"tools":[],
           "delegates":{"agents":["b","c"],"max_depth":2,
                         "fork_agents":["b"],"max_fork_history_bytes":1024}},
      "b":{"system_prompt":"","model":{},"tools":[]},
      "c":{"system_prompt":"","model":{},"tools":[]}
    },
    "main":"a"
  })";
  asio::io_context io;
  ToolRegistry host_tools(io);
  auto wf_or = WorkflowLoader::Load(spec, host_tools);
  ASSERT_TRUE(wf_or.ok()) << wf_or.status();
  const auto& d = (*wf_or)->spec().agents().at("a").delegates();
  ASSERT_EQ(d.fork_agents_size(), 1);
  EXPECT_EQ(d.fork_agents(0), "b");
  EXPECT_EQ(d.max_fork_history_bytes(), 1024u);
}

TEST(WorkflowLoaderTest, ForkAgentOutsideTheRosterIsRejected) {
  asio::io_context io;
  ToolRegistry host_tools(io);
  auto wf_or = WorkflowLoader::Load(
      ForkSpec(R"(,"fork_agents":["ghost"])"), host_tools);
  EXPECT_FALSE(wf_or.ok());
  EXPECT_TRUE(absl::StrContains(wf_or.status().message(), "fork_agents"));
}

TEST(WorkflowLoaderTest, ForkAgentsMustBeAnArrayOfNonEmptyStrings) {
  asio::io_context io;
  ToolRegistry host_tools(io);
  for (const char* extra :
       {R"(,"fork_agents":"b")", R"(,"fork_agents":[""])",
        R"(,"fork_agents":[42])"}) {
    auto wf_or = WorkflowLoader::Load(ForkSpec(extra), host_tools);
    EXPECT_FALSE(wf_or.ok()) << extra;
    EXPECT_TRUE(absl::StrContains(wf_or.status().message(), "fork_agents"))
        << extra;
  }
}

TEST(WorkflowLoaderTest, DuplicateForkAgentsAreRejected) {
  asio::io_context io;
  ToolRegistry host_tools(io);
  auto wf_or = WorkflowLoader::Load(
      ForkSpec(R"(,"fork_agents":["b","b"])"), host_tools);
  EXPECT_FALSE(wf_or.ok());
  EXPECT_TRUE(absl::StrContains(wf_or.status().message(), "duplicate"));
}

TEST(WorkflowLoaderTest, MaxForkHistoryBytesMustBeANonNegativeInteger) {
  asio::io_context io;
  ToolRegistry host_tools(io);
  for (const char* extra :
       {R"(,"max_fork_history_bytes":"big")", R"(,"max_fork_history_bytes":-1)",
        R"(,"max_fork_history_bytes":1.5)"}) {
    auto wf_or = WorkflowLoader::Load(ForkSpec(extra), host_tools);
    EXPECT_FALSE(wf_or.ok()) << extra;
    EXPECT_TRUE(
        absl::StrContains(wf_or.status().message(), "max_fork_history_bytes"))
        << extra;
  }
}

TEST(WorkflowLoaderTest, ZeroMaxForkHistoryBytesMeansUseTheDefault) {
  asio::io_context io;
  ToolRegistry host_tools(io);
  auto wf_or = WorkflowLoader::Load(
      ForkSpec(R"(,"fork_agents":["b"],"max_fork_history_bytes":0)"),
      host_tools);
  ASSERT_TRUE(wf_or.ok()) << wf_or.status();
  EXPECT_EQ((*wf_or)->spec().agents().at("a").delegates()
                .max_fork_history_bytes(),
            0u);
}

}  // namespace
}  // namespace agentflow::workflow
