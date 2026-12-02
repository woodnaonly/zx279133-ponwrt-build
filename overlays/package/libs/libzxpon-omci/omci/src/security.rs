// SPDX-License-Identifier: GPL-2.0-only

//! OMCI authentication and message integrity calculations.

use std::fs::File;
use std::io::{self, Read};

use aes::Aes128;
use cmac::{Cmac, Mac};

/* The MSK name derivation appends this fixed peer identity. */
const MSK_NAME_IDENTITY: [u8; 16] = [
    0x31, 0x41, 0x59, 0x26, 0x53, 0x58, 0x97, 0x93, 0x31, 0x41, 0x59, 0x26, 0x53, 0x58, 0x97, 0x93,
];

/// ITU-T G.988 Class 332 selected cryptographic algorithm.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum CryptoAlgorithm {
    AesCmac128 = 1,
    HmacSha256 = 2,
}

const SHA256_K: [u32; 64] = [
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
];

fn sha256(data: &[u8]) -> [u8; 32] {
    let mut state: [u32; 8] = [
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
    ];
    let bit_len = (data.len() as u64) * 8;
    let mut padded = Vec::with_capacity(((data.len() + 9 + 63) / 64) * 64);
    padded.extend_from_slice(data);
    padded.push(0x80);
    while padded.len() % 64 != 56 {
        padded.push(0);
    }
    padded.extend_from_slice(&bit_len.to_be_bytes());

    for block in padded.chunks_exact(64) {
        let mut w = [0u32; 64];
        for (i, chunk) in block.chunks_exact(4).enumerate() {
            w[i] = u32::from_be_bytes([chunk[0], chunk[1], chunk[2], chunk[3]]);
        }
        for i in 16..64 {
            let s0 = w[i - 15].rotate_right(7) ^ w[i - 15].rotate_right(18) ^ (w[i - 15] >> 3);
            let s1 = w[i - 2].rotate_right(17) ^ w[i - 2].rotate_right(19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16]
                .wrapping_add(s0)
                .wrapping_add(w[i - 7])
                .wrapping_add(s1);
        }

        let [mut a, mut b, mut c, mut d, mut e, mut f, mut g, mut h] = state;
        for i in 0..64 {
            let s1 = e.rotate_right(6) ^ e.rotate_right(11) ^ e.rotate_right(25);
            let ch = (e & f) ^ ((!e) & g);
            let temp1 = h
                .wrapping_add(s1)
                .wrapping_add(ch)
                .wrapping_add(SHA256_K[i])
                .wrapping_add(w[i]);
            let s0 = a.rotate_right(2) ^ a.rotate_right(13) ^ a.rotate_right(22);
            let maj = (a & b) ^ (a & c) ^ (b & c);
            let temp2 = s0.wrapping_add(maj);

            h = g;
            g = f;
            f = e;
            e = d.wrapping_add(temp1);
            d = c;
            c = b;
            b = a;
            a = temp1.wrapping_add(temp2);
        }

        state[0] = state[0].wrapping_add(a);
        state[1] = state[1].wrapping_add(b);
        state[2] = state[2].wrapping_add(c);
        state[3] = state[3].wrapping_add(d);
        state[4] = state[4].wrapping_add(e);
        state[5] = state[5].wrapping_add(f);
        state[6] = state[6].wrapping_add(g);
        state[7] = state[7].wrapping_add(h);
    }

    let mut out = [0u8; 32];
    for (dst, word) in out.chunks_exact_mut(4).zip(state.iter()) {
        dst.copy_from_slice(&word.to_be_bytes());
    }
    out
}

fn hmac_sha256(key: &[u8], message: &[u8]) -> [u8; 32] {
    let mut k_block = [0u8; 64];
    if key.len() > 64 {
        let digest = sha256(key);
        k_block[..32].copy_from_slice(&digest);
    } else {
        k_block[..key.len()].copy_from_slice(key);
    }

    let mut inner = Vec::with_capacity(64 + message.len());
    for byte in k_block {
        inner.push(byte ^ 0x36);
    }
    inner.extend_from_slice(message);
    let inner_hash = sha256(&inner);

    let mut outer = [0u8; 64 + 32];
    for (dst, byte) in outer[..64].iter_mut().zip(k_block.iter()) {
        *dst = *byte ^ 0x5c;
    }
    outer[64..].copy_from_slice(&inner_hash);
    sha256(&outer)
}

fn aes_cmac(key: &[u8; 16], message: &[u8]) -> [u8; 16] {
    let mut cmac = <Cmac<Aes128> as Mac>::new_from_slice(key)
        .expect("AES-CMAC-128 accepts a 16-byte key");
    cmac.update(message);
    cmac.finalize().into_bytes().into()
}

pub fn fill_random(bytes: &mut [u8]) -> io::Result<()> {
    File::open("/dev/urandom")?.read_exact(bytes)
}

pub fn authentication_result(
    key: &[u8; 16],
    olt_challenges: &[[u8; 16]],
    onu_challenges: &[[u8; 16]],
    identity: &[u8; 8],
    olt_first: bool,
) -> Option<[u8; 16]> {
    authentication_result_with_algo(
        key,
        olt_challenges,
        onu_challenges,
        identity,
        olt_first,
        CryptoAlgorithm::AesCmac128,
    )
    .and_then(|bytes| bytes.try_into().ok())
}

pub fn authentication_result_with_algo(
    key: &[u8; 16],
    olt_challenges: &[[u8; 16]],
    onu_challenges: &[[u8; 16]],
    identity: &[u8; 8],
    olt_first: bool,
    algo: CryptoAlgorithm,
) -> Option<Vec<u8>> {
    if olt_challenges.is_empty() || onu_challenges.len() != 1 {
        return None;
    }

    /*
     * Class 332 authentication result. The direction selects challenge
     * concatenation order: OLT|ONU for the ONU result and ONU|OLT for OLT
     * verification. Selected crypto 1 is AES-CMAC-128 (16B) and 2 is
     * HMAC-SHA-256 (32B).
     */
    let mut message = Vec::with_capacity(1 + (olt_challenges.len() + onu_challenges.len()) * 16 + identity.len());
    message.push(algo as u8);
    if olt_first {
        append_challenges(&mut message, olt_challenges);
        append_challenges(&mut message, onu_challenges);
    } else {
        append_challenges(&mut message, onu_challenges);
        append_challenges(&mut message, olt_challenges);
    }
    message.extend_from_slice(identity);
    match algo {
        CryptoAlgorithm::AesCmac128 => Some(aes_cmac(key, &message).to_vec()),
        CryptoAlgorithm::HmacSha256 => Some(hmac_sha256(key, &message).to_vec()),
    }
}

pub fn master_session_key(
    key: &[u8; 16],
    olt_challenges: &[[u8; 16]],
    onu_challenges: &[[u8; 16]],
) -> Option<[u8; 16]> {
    master_session_key_with_algo(key, olt_challenges, onu_challenges, CryptoAlgorithm::AesCmac128)
}

pub fn master_session_key_with_algo(
    key: &[u8; 16],
    olt_challenges: &[[u8; 16]],
    onu_challenges: &[[u8; 16]],
    algo: CryptoAlgorithm,
) -> Option<[u8; 16]> {
    session_value(key, olt_challenges, onu_challenges, &[], false, algo)
}

pub fn master_session_key_name(
    key: &[u8; 16],
    olt_challenges: &[[u8; 16]],
    onu_challenges: &[[u8; 16]],
) -> Option<[u8; 16]> {
    master_session_key_name_with_algo(
        key,
        olt_challenges,
        onu_challenges,
        CryptoAlgorithm::AesCmac128,
    )
}

pub fn master_session_key_name_with_algo(
    key: &[u8; 16],
    olt_challenges: &[[u8; 16]],
    onu_challenges: &[[u8; 16]],
    algo: CryptoAlgorithm,
) -> Option<[u8; 16]> {
    session_value(
        key,
        olt_challenges,
        onu_challenges,
        &MSK_NAME_IDENTITY,
        true,
        algo,
    )
}

fn session_value(
    key: &[u8; 16],
    olt_challenges: &[[u8; 16]],
    onu_challenges: &[[u8; 16]],
    identity: &[u8],
    onu_first: bool,
    algo: CryptoAlgorithm,
) -> Option<[u8; 16]> {
    if olt_challenges.is_empty() || onu_challenges.len() != 1 {
        return None;
    }
    let mut message = Vec::with_capacity((olt_challenges.len() + onu_challenges.len()) * 16 + identity.len());
    if onu_first {
        append_challenges(&mut message, onu_challenges);
        append_challenges(&mut message, olt_challenges);
    } else {
        append_challenges(&mut message, olt_challenges);
        append_challenges(&mut message, onu_challenges);
    }
    message.extend_from_slice(identity);
    match algo {
        CryptoAlgorithm::AesCmac128 => Some(aes_cmac(key, &message)),
        CryptoAlgorithm::HmacSha256 => {
            let digest = hmac_sha256(key, &message);
            let mut out = [0u8; 16];
            out.copy_from_slice(&digest[..16]);
            Some(out)
        }
    }
}

fn append_challenges(output: &mut Vec<u8>, challenges: &[[u8; 16]]) {
    for challenge in challenges {
        output.extend_from_slice(challenge);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn cmac_matches_nist_vector() {
        /* NIST SP 800-38B example 1 verifies the RustCrypto API and byte order. */
        let key = [
            0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6, 0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf,
            0x4f, 0x3c,
        ];
        let mut cmac = <Cmac<Aes128> as Mac>::new_from_slice(&key).unwrap();
        cmac.update(&[]);
        assert_eq!(
            cmac.finalize().into_bytes().as_slice(),
            [
                0xbb, 0x1d, 0x69, 0x29, 0xe9, 0x59, 0x37, 0x28, 0x7f, 0xa3, 0x7d, 0x12, 0x9b, 0x75,
                0x67, 0x46,
            ]
        );
    }

    #[test]
    fn sha256_and_hmac_sha256_match_rfc4231_vectors() {
        /* FIPS 180-4 SHA-256("abc") */
        assert_eq!(
            sha256(b"abc"),
            [
                0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40, 0xde, 0x5d, 0xae,
                0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61,
                0xf2, 0x00, 0x15, 0xad,
            ]
        );

        /* RFC 4231 Test Case 1 */
        let key1 = [0x0bu8; 20];
        assert_eq!(
            hmac_sha256(&key1, b"Hi There"),
            [
                0xb0, 0x34, 0x4c, 0x61, 0xd8, 0xdb, 0x38, 0x53, 0x5c, 0xa8, 0xaf, 0xce, 0xaf, 0x0b,
                0xf1, 0x2b, 0x88, 0x1d, 0xc2, 0x00, 0xc9, 0x83, 0x3d, 0xa7, 0x26, 0xe9, 0x37, 0x6c,
                0x2e, 0x32, 0xcf, 0xf7,
            ]
        );

        /* RFC 4231 Test Case 2 */
        assert_eq!(
            hmac_sha256(b"Jefe", b"what do ya want for nothing?"),
            [
                0x5b, 0xdc, 0xc1, 0x46, 0xbf, 0x60, 0x75, 0x4e, 0x6a, 0x04, 0x24, 0x26, 0x08, 0x95,
                0x75, 0xc7, 0x5a, 0x00, 0x3f, 0x08, 0x9d, 0x27, 0x39, 0x83, 0x9d, 0xec, 0x58, 0xb9,
                0x64, 0xec, 0x38, 0x43,
            ]
        );

        /* RFC 4231 Test Case 6 (key > 64 bytes) */
        let key6 = [0xaau8; 131];
        assert_eq!(
            hmac_sha256(&key6, b"Test Using Larger Than Block-Size Key - Hash Key First"),
            [
                0x60, 0xe4, 0x31, 0x59, 0x1e, 0xe0, 0xb6, 0x7f, 0x0d, 0x8a, 0x26, 0xaa, 0xcb, 0xf5,
                0xb7, 0x7f, 0x8e, 0x0b, 0xc6, 0x21, 0x37, 0x28, 0xc5, 0x14, 0x05, 0x46, 0x04, 0x0f,
                0x0e, 0xe3, 0x7f, 0x54,
            ]
        );
    }
}
