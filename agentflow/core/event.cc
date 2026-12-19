// Copyright 2026 ZenWayne
// SPDX-License-Identifier: Apache-2.0

// agentflow/core/event.cc
#include "agentflow/core/event.h"

#include <chrono>

namespace agentflow {

int64_t EventEmitter::NowMicros() {
  using namespace std::chrono;
  return duration_cast<microseconds>(
             system_clock::now().time_since_epoch())
      .count();
}

void EventEmitter::EmitToken(std::string_view node_id,
                             std::string_view token) {
  proto::TraceEvent ev;
  ev.set_kind(proto::TraceEvent::TOKEN);
  ev.set_node_id(std::string(node_id));
  ev.set_unix_micros(NowMicros());
  ev.mutable_token()->set_token(std::string(token));
  Emit(std::move(ev));
}

void EventEmitter::EmitNodeStart(std::string_view node_id) {
  proto::TraceEvent ev;
  ev.set_kind(proto::TraceEvent::NODE_START);
  ev.set_node_id(std::string(node_id));
  ev.set_unix_micros(NowMicros());
  ev.mutable_node_start();
  Emit(std::move(ev));
}

void EventEmitter::EmitNodeEnd(std::string_view node_id, bool cancelled,
                               bool failed) {
  proto::TraceEvent ev;
  ev.set_kind(proto::TraceEvent::NODE_END);
  ev.set_node_id(std::string(node_id));
  ev.set_unix_micros(NowMicros());
  auto* p = ev.mutable_node_end();
  p->set_cancelled(cancelled);
  p->set_failed(failed);
  Emit(std::move(ev));
}

void EventEmitter::EmitToolCall(std::string_view node_id,
                                std::string_view tool_name,
                                std::string_view args_json) {
  EmitToolCall(node_id, tool_name, args_json, "");
}

void EventEmitter::EmitToolCall(std::string_view node_id,
                                std::string_view tool_name,
                                std::string_view args_json,
                                std::string_view tool_call_id) {
  proto::TraceEvent ev;
  ev.set_kind(proto::TraceEvent::TOOL_CALL);
  ev.set_node_id(std::string(node_id));
  ev.set_unix_micros(NowMicros());
  auto* p = ev.mutable_tool_call();
  p->set_tool_name(std::string(tool_name));
  p->set_args_json(std::string(args_json));
  p->set_tool_call_id(std::string(tool_call_id));
  Emit(std::move(ev));
}

void EventEmitter::EmitToolReturn(std::string_view node_id,
                                  std::string_view tool_name,
                                  std::string_view result_json) {
  EmitToolReturn(node_id, tool_name, result_json, "");
}

void EventEmitter::EmitToolReturn(std::string_view node_id,
                                  std::string_view tool_name,
                                  std::string_view result_json,
                                  std::string_view tool_call_id) {
  proto::TraceEvent ev;
  ev.set_kind(proto::TraceEvent::TOOL_RETURN);
  ev.set_node_id(std::string(node_id));
  ev.set_unix_micros(NowMicros());
  auto* p = ev.mutable_tool_return();
  p->set_tool_name(std::string(tool_name));
  p->set_result_json(std::string(result_json));
  p->set_tool_call_id(std::string(tool_call_id));
  Emit(std::move(ev));
}

void EventEmitter::EmitEdgeFire(std::string_view from, std::string_view to,
                                int group) {
  proto::TraceEvent ev;
  ev.set_kind(proto::TraceEvent::EDGE_FIRE);
  ev.set_unix_micros(NowMicros());
  auto* p = ev.mutable_edge_fire();
  p->set_from_node(std::string(from));
  p->set_to_node(std::string(to));
  p->set_activation_group(group);
  Emit(std::move(ev));
}

void EventEmitter::EmitNodeFailed(std::string_view node_id,
                                  std::string_view type,
                                  std::string_view message) {
  proto::TraceEvent ev;
  ev.set_kind(proto::TraceEvent::NODE_FAILED);
  ev.set_node_id(std::string(node_id));
  ev.set_unix_micros(NowMicros());
  auto* p = ev.mutable_failure();
  p->set_node_id(std::string(node_id));
  p->set_type(std::string(type));
  p->set_message(std::string(message));
  Emit(std::move(ev));
}

void EventEmitter::EmitGraphDone(bool failed) {
  proto::TraceEvent ev;
  ev.set_kind(proto::TraceEvent::GRAPH_DONE);
  ev.set_unix_micros(NowMicros());
  ev.mutable_graph_done()->set_failed(failed);
  Emit(std::move(ev));
}

void EventEmitter::EmitWorkflowRegistered(std::string_view name,
                                            std::string_view version,
                                            bool signed_value,
                                            std::string_view key_id) {
  proto::TraceEvent ev;
  ev.set_kind(proto::TraceEvent::WORKFLOW_REGISTERED);
  ev.set_unix_micros(NowMicros());
  auto* p = ev.mutable_workflow_registered();
  p->set_name(std::string(name));
  p->set_version(std::string(version));
  p->set_signed_(signed_value);
  p->set_key_id(std::string(key_id));
  Emit(std::move(ev));
}

void EventEmitter::EmitWorkflowUnregistered(std::string_view name,
                                              std::string_view version) {
  proto::TraceEvent ev;
  ev.set_kind(proto::TraceEvent::WORKFLOW_UNREGISTERED);
  ev.set_unix_micros(NowMicros());
  auto* p = ev.mutable_workflow_unregistered();
  p->set_name(std::string(name));
  p->set_version(std::string(version));
  Emit(std::move(ev));
}

void EventEmitter::EmitSubAgentStart(std::string_view parent_agent,
                                       std::string_view child_agent,
                                       std::string_view invocation_id,
                                       std::string_view root_invocation_id,
                                       uint32_t depth,
                                       std::string_view goal) {
  proto::TraceEvent ev;
  ev.set_kind(proto::TraceEvent::SUB_AGENT_START);
  ev.set_unix_micros(NowMicros());
  auto* p = ev.mutable_sub_agent_start();
  p->set_parent_agent(std::string(parent_agent));
  p->set_child_agent(std::string(child_agent));
  p->set_invocation_id(std::string(invocation_id));
  p->set_root_invocation_id(std::string(root_invocation_id));
  p->set_depth(depth);
  p->set_goal(std::string(goal));
  Emit(std::move(ev));
}

void EventEmitter::EmitSubAgentEnd(std::string_view invocation_id,
                                     uint32_t depth,
                                     bool success,
                                     std::string_view error_kind,
                                     uint32_t output_chars) {
  proto::TraceEvent ev;
  ev.set_kind(proto::TraceEvent::SUB_AGENT_END);
  ev.set_unix_micros(NowMicros());
  auto* p = ev.mutable_sub_agent_end();
  p->set_invocation_id(std::string(invocation_id));
  p->set_depth(depth);
  p->set_success(success);
  p->set_error_kind(std::string(error_kind));
  p->set_output_chars(output_chars);
  Emit(std::move(ev));
}

void EventEmitter::EmitSubAgentExtractFailed(std::string_view invocation_id,
                                                std::string_view json_path) {
  proto::TraceEvent ev;
  ev.set_kind(proto::TraceEvent::SUB_AGENT_EXTRACT_FAILED);
  ev.set_unix_micros(NowMicros());
  auto* p = ev.mutable_sub_agent_extract_failed();
  p->set_invocation_id(std::string(invocation_id));
  p->set_json_path(std::string(json_path));
  Emit(std::move(ev));
}

}  // namespace agentflow
