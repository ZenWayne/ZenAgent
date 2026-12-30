// agentflow/inference/openai/tool_output_summary.h
//
// Tool output error detection, nested MCP JSON envelope unwrapping, generic
// argument pointer extraction, and single-line masked placeholder formatting.
#ifndef AGENTFLOW_INFERENCE_OPENAI_TOOL_OUTPUT_SUMMARY_H_
#define AGENTFLOW_INFERENCE_OPENAI_TOOL_OUTPUT_SUMMARY_H_

#include <cstddef>
#include <string>
#include <string_view>

namespace agentflow::openai::compaction_internal {

inline constexpr std::string_view kMaskedToolPrefix = "[Tool Output Masked";
inline constexpr std::string_view kSupersededToolPrefix =
    "[Superseded by newer identical tool read";

bool IsToolErrorContent(std::string_view text);

std::string ExtractToolArgPointers(std::string_view canonical_args,
                                   std::size_t max_chars = 96);

std::string FormatMaskedToolPlaceholder(std::string_view tool_name,
                                        std::string_view call_id,
                                        std::string_view arg_pointers,
                                        std::size_t orig_chars, bool is_error,
                                        std::string_view orig_content,
                                        std::size_t max_summary_chars);

std::string FormatSupersededToolPlaceholder(std::string_view tool_name,
                                            std::string_view call_id,
                                            std::string_view arg_pointers,
                                            std::string_view superseded_by,
                                            std::size_t orig_chars);

}  // namespace agentflow::openai::compaction_internal

#endif  // AGENTFLOW_INFERENCE_OPENAI_TOOL_OUTPUT_SUMMARY_H_
