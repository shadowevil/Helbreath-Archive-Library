## Hba.Core reads stay safe under concurrent unloads, and a header peek tells whether an archive is encrypted

**Fixed**
- Reading an entry while another thread unloads it no longer returns nothing; at worst the entry is decoded again.

**Added**
- Hba.Core can tell whether a file is an archive and whether it is encrypted without a key or a full open, and `hbacs peek` prints the same.

Summary: Programs built on Hba.Core can read entries from several threads safely and can ask for a key before opening an encrypted archive. (2026-10-31)
