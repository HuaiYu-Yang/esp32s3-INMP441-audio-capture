#pragma once

#include <Arduino.h>
#include <stdint.h>
#include <string.h>

namespace embedded_flash_fs {

enum FileState : uint8_t {
  FILE_STATE_EMPTY = 0,
  FILE_STATE_WRITING = 1,
  FILE_STATE_ACTIVE = 2,
  FILE_STATE_DELETED = 3,
};

struct FreeExtent {
  uint32_t startAddr;
  uint32_t lengthBytes;
};

template <size_t MaxFiles, size_t FileNameLen, size_t MaxFreeExtents>
struct Header {
  uint32_t magic;
  uint32_t version;
  uint32_t bootCount;
  uint32_t nextTriggerCount;
  uint32_t nextWriteAddr;
  uint32_t fsRevision;
  uint32_t crc32;
  uint32_t reserved[9];
};

template <size_t FileNameLen>
struct Entry {
  char name[FileNameLen];
  uint32_t startAddr;
  uint32_t sizeBytes;
  uint32_t allocatedBytes;
  uint32_t createdEpoch;
  uint32_t triggerCount;
  uint32_t deletedEpoch;
  uint8_t format;
  uint8_t state;
  uint8_t reserved[6];
};

template <size_t MaxFiles, size_t FileNameLen, size_t MaxFreeExtents>
struct State {
  Header<MaxFiles, FileNameLen, MaxFreeExtents> header;
  Entry<FileNameLen> entries[MaxFiles];
  FreeExtent freeExtents[MaxFreeExtents];
};

template <size_t MaxFiles, size_t FileNameLen, size_t MaxFreeExtents>
inline void bumpRevision(State<MaxFiles, FileNameLen, MaxFreeExtents> &state) {
  state.header.fsRevision += 1;
}

template <size_t MaxFiles, size_t FileNameLen, size_t MaxFreeExtents>
inline void initEmpty(State<MaxFiles, FileNameLen, MaxFreeExtents> &state, uint32_t magic, uint32_t version, uint32_t dataStartAddr) {
  memset(&state, 0, sizeof(state));
  state.header.magic = magic;
  state.header.version = version;
  state.header.nextTriggerCount = 1;
  state.header.nextWriteAddr = dataStartAddr;
  state.header.fsRevision = 1;
}

template <size_t MaxFiles, size_t FileNameLen, size_t MaxFreeExtents>
inline uint32_t crc32OfState(State<MaxFiles, FileNameLen, MaxFreeExtents> state, uint32_t (*crc32_update)(uint32_t, const uint8_t *, size_t)) {
  state.header.crc32 = 0;
  return crc32_update(0, reinterpret_cast<const uint8_t *>(&state), sizeof(state));
}

template <size_t MaxFiles, size_t FileNameLen, size_t MaxFreeExtents>
inline bool validateState(const State<MaxFiles, FileNameLen, MaxFreeExtents> &state, uint32_t magic, uint32_t version, uint32_t (*crc32_update)(uint32_t, const uint8_t *, size_t)) {
  if (state.header.magic != magic || state.header.version != version) {
    return false;
  }
  return state.header.crc32 == crc32OfState(state, crc32_update);
}

template <size_t FileNameLen>
inline void copyName(char (&dst)[FileNameLen], const String &src) {
  strncpy(dst, src.c_str(), FileNameLen - 1);
  dst[FileNameLen - 1] = '\0';
}

template <size_t MaxFiles, size_t FileNameLen, size_t MaxFreeExtents>
inline int findByName(const State<MaxFiles, FileNameLen, MaxFreeExtents> &state, const String &name, bool includeDeleted = false) {
  for (size_t i = 0; i < MaxFiles; ++i) {
    const auto &entry = state.entries[i];
    if (entry.state == FILE_STATE_EMPTY) {
      continue;
    }
    if (!includeDeleted && entry.state != FILE_STATE_ACTIVE) {
      continue;
    }
    if (name == entry.name) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

template <size_t MaxFiles, size_t FileNameLen, size_t MaxFreeExtents>
inline int findReusableSlot(const State<MaxFiles, FileNameLen, MaxFreeExtents> &state) {
  for (size_t i = 0; i < MaxFiles; ++i) {
    if (state.entries[i].state == FILE_STATE_EMPTY) {
      return static_cast<int>(i);
    }
  }
  for (size_t i = 0; i < MaxFiles; ++i) {
    if (state.entries[i].state == FILE_STATE_DELETED) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

template <size_t MaxFiles, size_t FileNameLen, size_t MaxFreeExtents>
inline uint32_t maxAllocatedEnd(const State<MaxFiles, FileNameLen, MaxFreeExtents> &state, uint32_t dataStartAddr) {
  uint32_t maxEnd = dataStartAddr;
  for (size_t i = 0; i < MaxFiles; ++i) {
    const auto &entry = state.entries[i];
    if (entry.state == FILE_STATE_EMPTY) {
      continue;
    }
    const uint32_t endAddr = entry.startAddr + entry.allocatedBytes;
    if (endAddr > maxEnd) {
      maxEnd = endAddr;
    }
  }
  return maxEnd;
}

template <size_t MaxFiles, size_t FileNameLen, size_t MaxFreeExtents>
inline uint32_t nextWriteAddr(const State<MaxFiles, FileNameLen, MaxFreeExtents> &state, uint32_t dataStartAddr, uint32_t alignBytes) {
  const uint32_t rawAddr = state.header.nextWriteAddr > dataStartAddr ? state.header.nextWriteAddr : maxAllocatedEnd(state, dataStartAddr);
  return (rawAddr + alignBytes - 1) & ~(alignBytes - 1);
}

template <size_t MaxFiles, size_t FileNameLen, size_t MaxFreeExtents>
inline uint32_t bytesLive(const State<MaxFiles, FileNameLen, MaxFreeExtents> &state) {
  uint32_t total = 0;
  for (size_t i = 0; i < MaxFiles; ++i) {
    if (state.entries[i].state == FILE_STATE_ACTIVE) {
      total += state.entries[i].sizeBytes;
    }
  }
  return total;
}

template <size_t MaxFiles, size_t FileNameLen, size_t MaxFreeExtents>
inline uint32_t bytesReclaimable(const State<MaxFiles, FileNameLen, MaxFreeExtents> &state) {
  uint32_t total = 0;
  for (size_t i = 0; i < MaxFiles; ++i) {
    if (state.entries[i].state == FILE_STATE_DELETED) {
      total += state.entries[i].allocatedBytes;
    }
  }
  return total;
}

template <size_t MaxFiles, size_t FileNameLen, size_t MaxFreeExtents>
inline uint32_t bytesReusable(const State<MaxFiles, FileNameLen, MaxFreeExtents> &state) {
  uint32_t total = 0;
  for (size_t i = 0; i < MaxFreeExtents; ++i) {
    total += state.freeExtents[i].lengthBytes;
  }
  return total;
}

template <size_t MaxFiles, size_t FileNameLen, size_t MaxFreeExtents>
inline uint32_t activeCount(const State<MaxFiles, FileNameLen, MaxFreeExtents> &state) {
  uint32_t count = 0;
  for (size_t i = 0; i < MaxFiles; ++i) {
    if (state.entries[i].state == FILE_STATE_ACTIVE) {
      ++count;
    }
  }
  return count;
}

template <size_t MaxFiles, size_t FileNameLen, size_t MaxFreeExtents>
inline int findFreeExtentSlot(const State<MaxFiles, FileNameLen, MaxFreeExtents> &state) {
  for (size_t i = 0; i < MaxFreeExtents; ++i) {
    if (state.freeExtents[i].lengthBytes == 0) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

template <size_t MaxFiles, size_t FileNameLen, size_t MaxFreeExtents>
inline void sortAndMergeFreeExtents(State<MaxFiles, FileNameLen, MaxFreeExtents> &state) {
  for (size_t i = 0; i < MaxFreeExtents; ++i) {
    for (size_t j = i + 1; j < MaxFreeExtents; ++j) {
      if (state.freeExtents[j].lengthBytes == 0) {
        continue;
      }
      if (state.freeExtents[i].lengthBytes == 0 || state.freeExtents[j].startAddr < state.freeExtents[i].startAddr) {
        const FreeExtent tmp = state.freeExtents[i];
        state.freeExtents[i] = state.freeExtents[j];
        state.freeExtents[j] = tmp;
      }
    }
  }

  for (size_t i = 0; i + 1 < MaxFreeExtents; ++i) {
    auto &a = state.freeExtents[i];
    if (a.lengthBytes == 0) {
      continue;
    }
    for (size_t j = i + 1; j < MaxFreeExtents; ++j) {
      auto &b = state.freeExtents[j];
      if (b.lengthBytes == 0) {
        continue;
      }
      if (a.startAddr + a.lengthBytes == b.startAddr) {
        a.lengthBytes += b.lengthBytes;
        b.startAddr = 0;
        b.lengthBytes = 0;
      }
    }
  }
}

template <size_t MaxFiles, size_t FileNameLen, size_t MaxFreeExtents>
inline bool addFreeExtent(State<MaxFiles, FileNameLen, MaxFreeExtents> &state, uint32_t startAddr, uint32_t lengthBytes) {
  if (lengthBytes == 0) {
    return true;
  }
  const int slot = findFreeExtentSlot(state);
  if (slot < 0) {
    return false;
  }
  state.freeExtents[slot].startAddr = startAddr;
  state.freeExtents[slot].lengthBytes = lengthBytes;
  sortAndMergeFreeExtents(state);
  bumpRevision(state);
  return true;
}

template <size_t MaxFiles, size_t FileNameLen, size_t MaxFreeExtents>
inline bool allocateExtent(State<MaxFiles, FileNameLen, MaxFreeExtents> &state, uint32_t neededBytes, uint32_t &startAddrOut) {
  for (size_t i = 0; i < MaxFreeExtents; ++i) {
    auto &extent = state.freeExtents[i];
    if (extent.lengthBytes < neededBytes) {
      continue;
    }
    startAddrOut = extent.startAddr;
    extent.startAddr += neededBytes;
    extent.lengthBytes -= neededBytes;
    if (extent.lengthBytes == 0) {
      extent.startAddr = 0;
    }
    sortAndMergeFreeExtents(state);
    return true;
  }
  return false;
}

template <size_t MaxFiles, size_t FileNameLen, size_t MaxFreeExtents>
inline int beginWrite(State<MaxFiles, FileNameLen, MaxFreeExtents> &state, const String &name, uint32_t startAddr, uint32_t expectedSize, uint32_t allocatedBytes, uint32_t createdEpoch, uint32_t triggerCount, uint8_t format) {
  const int slot = findReusableSlot(state);
  if (slot < 0) {
    return -1;
  }
  auto &entry = state.entries[slot];
  memset(&entry, 0, sizeof(entry));
  copyName(entry.name, name);
  entry.startAddr = startAddr;
  entry.sizeBytes = expectedSize;
  entry.allocatedBytes = allocatedBytes;
  entry.createdEpoch = createdEpoch;
  entry.triggerCount = triggerCount;
  entry.deletedEpoch = 0;
  entry.format = format;
  entry.state = FILE_STATE_WRITING;
  return slot;
}

template <size_t MaxFiles, size_t FileNameLen, size_t MaxFreeExtents>
inline void commitWrite(State<MaxFiles, FileNameLen, MaxFreeExtents> &state, int slot, uint32_t actualSize, uint32_t nextWriteAddrValue) {
  auto &entry = state.entries[slot];
  entry.sizeBytes = actualSize;
  entry.state = FILE_STATE_ACTIVE;
  state.header.nextTriggerCount = entry.triggerCount + 1;
  if (nextWriteAddrValue > state.header.nextWriteAddr) {
    state.header.nextWriteAddr = nextWriteAddrValue;
  }
  bumpRevision(state);
}

template <size_t MaxFiles, size_t FileNameLen, size_t MaxFreeExtents>
inline void abortWrite(State<MaxFiles, FileNameLen, MaxFreeExtents> &state, int slot) {
  memset(&state.entries[slot], 0, sizeof(state.entries[slot]));
}

template <size_t MaxFiles, size_t FileNameLen, size_t MaxFreeExtents>
inline bool markDeletedByName(State<MaxFiles, FileNameLen, MaxFreeExtents> &state, const String &name, uint32_t deletedEpoch) {
  const int idx = findByName(state, name, false);
  if (idx < 0) {
    return false;
  }
  state.entries[idx].state = FILE_STATE_DELETED;
  state.entries[idx].deletedEpoch = deletedEpoch;
  if (!addFreeExtent(state, state.entries[idx].startAddr, state.entries[idx].allocatedBytes)) {
    return false;
  }
  return true;
}

template <size_t MaxFiles, size_t FileNameLen, size_t MaxFreeExtents>
inline uint32_t purgeDeletedEntries(State<MaxFiles, FileNameLen, MaxFreeExtents> &state) {
  uint32_t purged = 0;
  for (size_t i = 0; i < MaxFiles; ++i) {
    if (state.entries[i].state == FILE_STATE_DELETED) {
      memset(&state.entries[i], 0, sizeof(state.entries[i]));
      ++purged;
    }
  }
  if (purged > 0) {
    bumpRevision(state);
  }
  return purged;
}

template <size_t MaxFiles, size_t FileNameLen, size_t MaxFreeExtents>
inline size_t collectSortedActiveIndices(const State<MaxFiles, FileNameLen, MaxFreeExtents> &state, int *indices, size_t maxCount) {
  size_t count = 0;
  for (size_t i = 0; i < MaxFiles && count < maxCount; ++i) {
    if (state.entries[i].state == FILE_STATE_ACTIVE) {
      indices[count++] = static_cast<int>(i);
    }
  }
  for (size_t i = 0; i < count; ++i) {
    for (size_t j = i + 1; j < count; ++j) {
      const auto &a = state.entries[indices[i]];
      const auto &b = state.entries[indices[j]];
      bool swap = false;
      if (a.createdEpoch > b.createdEpoch) {
        swap = true;
      } else if (a.createdEpoch == b.createdEpoch && strcmp(a.name, b.name) > 0) {
        swap = true;
      }
      if (swap) {
        const int tmp = indices[i];
        indices[i] = indices[j];
        indices[j] = tmp;
      }
    }
  }
  return count;
}

}  // namespace embedded_flash_fs
