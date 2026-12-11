#pragma once

#include <optional>
#include <string>

#include "net/Http.h"

// A small on-disk cache of GET answers for requests that set cache_for, so a few API lists
// survive a restart. Bodies over 2 MB aren't kept, the folder stays under 8 MB and entries
// untouched for 30 days go. Requests carrying an Authorization header are never cached.
namespace mira::net::cache {

struct Stored {
  Response response;
  bool fresh = false;  // younger than the request's cache_for
};

bool Eligible(const Request& request);

std::optional<Stored> Lookup(const Request& request);

// Keeps a 200 answer, then trims the folder.
void Save(const Request& request, const Response& response);

// A 304 made the stored answer current again.
void Touch(const Request& request);

}  // namespace mira::net::cache
