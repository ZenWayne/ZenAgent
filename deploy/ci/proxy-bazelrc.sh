#!/usr/bin/env bash
# Translate the runner's http(s) proxy environment into Bazel JVM arguments.
#
# Bazel downloads modules / http_archive / maven artifacts from the Bazel server
# JVM, which ignores http_proxy and https_proxy. The runner provides the proxy
# as plain env vars (host.containers.internal:10809 in the Forgejo job), so the
# workflow derives a throwaway bazelrc instead of pinning a machine address in
# the repository.
#
# Usage: proxy-bazelrc.sh <output-file>
# Writes JVM download timeouts (always) and proxy settings (when configured).
set -euo pipefail

[[ $# == 1 ]] || { echo 'usage: proxy-bazelrc.sh <output-file>' >&2; exit 1; }
output=$1
: >"$output"

connect_timeout_ms=${CI_DOWNLOAD_CONNECT_TIMEOUT_MS:-30000}
read_timeout_ms=${CI_DOWNLOAD_READ_TIMEOUT_MS:-120000}
[[ $connect_timeout_ms =~ ^[0-9]+$ && $connect_timeout_ms -ge 1000 ]] || {
  echo "ci proxy: invalid CI_DOWNLOAD_CONNECT_TIMEOUT_MS: $connect_timeout_ms" >&2
  exit 1
}
[[ $read_timeout_ms =~ ^[0-9]+$ && $read_timeout_ms -ge 5000 ]] || {
  echo "ci proxy: invalid CI_DOWNLOAD_READ_TIMEOUT_MS: $read_timeout_ms" >&2
  exit 1
}

{
  printf 'startup --host_jvm_args=-Dsun.net.client.defaultConnectTimeout=%s\n' "$connect_timeout_ms"
  printf 'startup --host_jvm_args=-Dsun.net.client.defaultReadTimeout=%s\n' "$read_timeout_ms"
} >>"$output"

proxy=${https_proxy:-${HTTPS_PROXY:-${http_proxy:-${HTTP_PROXY:-}}}}
[[ -n $proxy ]] || { echo "ci proxy: no proxy configured (timeouts=${connect_timeout_ms}/${read_timeout_ms}ms); Bazel downloads go direct"; exit 0; }

[[ $proxy =~ ^[a-z]+://([^/:]+):([0-9]+)/?$ ]] || {
  echo "ci proxy: unsupported proxy form (expected scheme://host:port): $proxy" >&2
  exit 1
}
host=${BASH_REMATCH[1]}
port=${BASH_REMATCH[2]}

{
  for scheme in http https; do
    printf 'startup --host_jvm_args=-D%s.proxyHost=%s\n' "$scheme" "$host"
    printf 'startup --host_jvm_args=-D%s.proxyPort=%s\n' "$scheme" "$port"
  done
  printf 'startup --host_jvm_args=-Dhttp.nonProxyHosts=localhost|127.0.0.1|[::1]|host.containers.internal|zen-bazel-cache|*.vm-local-infra|*.svc|*.cluster.local|maven.aliyun.com|*.aliyun.com|mirrors.tencent.com|mirrors.cloud.tencent.com|cdn.azul.com|*.azul.com|bcr.bazel.build|releases.bazel.build\n'
} >>"$output"

echo "ci proxy: Bazel JVM uses $host:$port (timeouts=${connect_timeout_ms}/${read_timeout_ms}ms)"
