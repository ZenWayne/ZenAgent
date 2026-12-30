// agentflow/runtime/session_pipeline.h
//
// Bidirectional bounded session IO pipeline pairing an inbound event mailbox
// and an outbound streaming frame mailbox on the session's ActorStrand,
// decoupling upstream event ingest from downstream client batch flushing with
// end-to-end backpressure.
#ifndef AGENTFLOW_RUNTIME_SESSION_PIPELINE_H_
#define AGENTFLOW_RUNTIME_SESSION_PIPELINE_H_

#include <utility>

#include "agentflow/runtime/actor_scheduler.h"
#include "agentflow/runtime/session_mailbox.h"

namespace agentflow::runtime {

struct SessionPipelineOptions {
  SessionMailboxOptions inbound;
  SessionMailboxOptions outbound;
};

// Bidirectional bounded session IO pipeline pairing an inbound event mailbox
// and an outbound streaming frame mailbox on the session's ActorStrand.
template <typename InEvent, typename OutFrame>
class SessionPipeline {
 public:
  explicit SessionPipeline(ActorStrand strand,
                           SessionPipelineOptions options = {})
      : strand_(std::move(strand)),
        inbound_(strand_, options.inbound),
        outbound_(strand_, options.outbound) {}

  SessionPipeline(const SessionPipeline&) = delete;
  SessionPipeline& operator=(const SessionPipeline&) = delete;

  [[nodiscard]] ActorStrand strand() const noexcept { return strand_; }
  SessionMailbox<InEvent>& inbound() noexcept { return inbound_; }
  const SessionMailbox<InEvent>& inbound() const noexcept { return inbound_; }
  SessionMailbox<OutFrame>& outbound() noexcept { return outbound_; }
  const SessionMailbox<OutFrame>& outbound() const noexcept {
    return outbound_;
  }

  void CloseInbound() { inbound_.Close(); }
  void CloseOutbound() { outbound_.Close(); }
  void CloseAll() {
    inbound_.Close();
    outbound_.Close();
  }

 private:
  ActorStrand strand_;
  SessionMailbox<InEvent> inbound_;
  SessionMailbox<OutFrame> outbound_;
};

}  // namespace agentflow::runtime

#endif  // AGENTFLOW_RUNTIME_SESSION_PIPELINE_H_
