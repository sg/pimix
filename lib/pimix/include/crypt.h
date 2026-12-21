#ifndef PIMIX_CRYPT_H
#define PIMIX_CRYPT_H

// What a password is kept as: "$pbkdf2-sha256$ROUNDS$SALT$HASH", where HASH is 64 hexadecimal
// digits of PBKDF2 with HMAC-SHA-256 over the password, with the characters of SALT as its
// salt. `setting` is such a text, of which only the rounds and the salt are used, and the
// whole text comes back in memory that the next call uses again; NULL if it cannot be read.
char *crypt(const char *key, const char *setting);

// The rounds a new password is given, which took 0.6 s in the simulator. It is far fewer than
// a desktop would use, so what protects a password here is chiefly that only root can read
// the file it is kept in.
#define CRYPT_ROUNDS 2000

#endif
