#pragma once

// Setup result. Returned instead of exiting or throwing, because Swift cannot
// catch C++ exceptions. Details are printed to stderr.
enum class NetworkStatus {
  ok,
  remoteUnavailable, // could not look up the remote, or make a socket for it
  listenUnavailable, // could not bind the local port (often already in use)
};
