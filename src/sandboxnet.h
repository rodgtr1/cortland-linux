#pragma once

// The parts of a sandboxed pane's "only listed hosts" network, which must
// agree on these. The sandbox has no network of its own (--unshare-net);
// programs in it use an HTTP proxy at 127.0.0.1:kSandboxProxyPort. There
// cortland-sandbox-net passes each connection on to a Unix socket mounted from
// outside, where cortlandd's EgressProxy decides. No Qt here: the helper has none.

// Below the range Linux picks outgoing ports from (32768 up), and not one a dev
// server is likely to want.
inline constexpr unsigned short kSandboxProxyPort = 19128;
// Installed beside cortlandd.
inline constexpr char kSandboxNetHelper[] = "cortland-sandbox-net";
