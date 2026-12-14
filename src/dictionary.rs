//! Frozen Swiss-style index for read-only GDScript constants. The original
//! Dictionary remains authoritative for iteration and non-integer keys.
use crate::{Result, fatal};

pub(crate) fn build(words: &[u32]) -> Result<(u32, Vec<u8>)> {
    if !words.len().is_multiple_of(4) || !(16..=65536).contains(&(words.len() / 4)) {
        return Err(fatal("invalid frozen dictionary"));
    }
    let count = words.len() / 4;
    let cap = (count * 8).div_ceil(7).next_power_of_two();
    let mut bytes = vec![0u8; cap * 17];
    bytes[..cap].fill(128);
    let mask = cap / 16 - 1;
    for pair in words.as_chunks::<4>().0 {
        let join = |a, b| u64::from(a) | (u64::from(b) << 32);
        let key = join(pair[0], pair[1]);
        let value = join(pair[2], pair[3]);
        let h = (key ^ (key >> 32)).wrapping_mul(0xd6e8_feb8_6659_fd93);
        let h = h ^ (h >> 32);
        let mut group = ((h >> 7) as usize) & mask;
        for step in 1..=mask + 1 {
            let start = group * 16;
            if let Some(lane) = bytes[start..start + 16].iter().position(|&b| b == 128) {
                let i = start + lane;
                bytes[i] = (h & 127) as u8;
                let k = cap + 8 * i;
                let v = cap * 9 + 8 * i;
                bytes[k..k + 8].copy_from_slice(&key.to_le_bytes());
                bytes[v..v + 8].copy_from_slice(&value.to_le_bytes());
                break;
            }
            group = (group + step) & mask;
        }
    }
    Ok((cap as u32, bytes))
}
