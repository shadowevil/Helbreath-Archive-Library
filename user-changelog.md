## Debug hba.lib hashes at Release speed

**Changed**
- Debug builds of the C++ library read assets 16-24% faster: the content hash check on every read now runs at Release speed, and it is still enforced.

Summary: Debug builds of the library no longer slow asset loading with unoptimized hashing. (2026-09-30)
