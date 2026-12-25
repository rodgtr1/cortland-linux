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
// Where the sandbox has the helper, and the folder with the proxy's socket: the
// same place whatever they are outside, and under nothing a person would mount.
inline constexpr char kSandboxNetInside[] = "/.cortland-net";
// The socket's name in its folder.
inline constexpr char kSandboxProxySocket[] = "p.sock";
// Set inside to the listed hosts, separated by spaces. It is also how a
// sandbox's own arguments say what it was limited to (Sandbox::listedHosts).
inline constexpr char kSandboxHostsVariable[] = "CORTLAND_SANDBOX_HOSTS";
// The helper's exit status when it couldn't start its part; the program never ran.
inline constexpr int kSandboxNetFailed = 125;
