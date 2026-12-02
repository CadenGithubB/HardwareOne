#include "System_MeshPeers.h"

#if ENABLE_ESPNOW

#include <cstring>

namespace MeshPeers {

bool isReachable(const uint8_t mac[6]) {
  MeshPeerHealth* h = getMeshPeerHealth(mac, false);
  return h && meshPeerLinkOf(h) == MeshLink::TwoWay;
}

bool isKnown(const uint8_t mac[6]) {
  return getMeshPeerMeta(mac, false) != nullptr;
}

String displayName(const uint8_t mac[6]) {
  // Prefer user-set friendlyName, fall back to auto-generated name from the
  // metadata table, then the paired-registry name. The copy is taken under
  // the lock a peer removal holds; "" becomes "Unknown" so the result is
  // never empty.
  char name[sizeof(MeshPeerMeta::friendlyName)];
  espnowPeerDisplayNameCopy(mac, name, sizeof(name));
  if (name[0]) return String(name);
  return "Unknown";
}

int countByRoom(const char* room) {
  return countMeshPeerMetaByRoom(room);
}

} // namespace MeshPeers

#endif // ENABLE_ESPNOW
