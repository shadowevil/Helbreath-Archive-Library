#pragma once

#include <stdexcept>

// The error aead_decrypt throws when a ciphertext does not authenticate (the GCM tag check
// failed): the key is wrong or the bytes were changed. Every other aead_decrypt failure (a blob
// too short to carry a tag, a bad nonce or key length, a CNG provider error) stays a plain
// std::runtime_error, so archive::verify_key() can count failed authentications without
// mistaking a broken crypto provider for a wrong key. Internal to the library: callers of the
// public API still see a std::runtime_error, with the message they always saw.

namespace hb::hba::detail
{

class aead_authentication_failed : public std::runtime_error
{
public:
	using std::runtime_error::runtime_error;
};

} // namespace hb::hba::detail
