// AES-128, one block after another: the systems each have their own library for it, and Koi only needs this.
#pragma once

#include <string>

std::string aes_encrypt(const std::string& key, std::string data);  // key: 16 bytes; data: whole blocks of 16
std::string aes_decrypt(const std::string& key, std::string data);
