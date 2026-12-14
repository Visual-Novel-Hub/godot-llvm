#![no_std]
use hashbrown::HashTable;
type Map = HashTable<(i64, i64)>;
fn hash(k: i64) -> u64 {
    let h = k as u64;
    let x = (h ^ (h >> 32)).wrapping_mul(0xd6e8_feb8_6659_fd93);
    x ^ (x >> 32)
}
#[unsafe(no_mangle)]
pub extern "C" fn hb_get(m: &Map, k: i64, default: i64) -> i64 {
    m.find(hash(k), |&(key, _)| key == k)
        .map_or(default, |&(_, v)| v)
}
#[unsafe(no_mangle)]
pub extern "C" fn hb_put(m: &mut Map, k: i64, value: i64) {
    if let Some(pair) = m.find_mut(hash(k), |&(key, _)| key == k) {
        pair.1 = value;
    } else {
        m.insert_unique(hash(k), (k, value), |&(key, _)| hash(key));
    }
}

#[test]
fn replacing_a_key_preserves_length() {
    let mut m = Map::new();
    for i in -4096..4096 {
        hb_put(&mut m, i, 3 * i);
    }
    hb_put(&mut m, -1, 50);
    assert_eq!(m.len(), 8192);
    for i in -4096..4096 {
        assert_eq!(hb_get(&m, i, -9), if i == -1 { 50 } else { 3 * i });
    }
    assert_eq!(hb_get(&m, 4096, -9), -9);
}
