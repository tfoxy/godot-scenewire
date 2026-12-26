//! Canonical keys and keyIds. A producer and a client agree on a take only when both spell
//! the key byte for byte alike.

use sha2::{Digest, Sha256};

use crate::{require, Hex, KeyId, ProtocolError};

pub const KEY_MAX_BYTES: usize = 512;
/// Significant digits that always recover a float32.
const MAX_DIGITS: usize = 9;

/// .NET `float.ToString("R", InvariantCulture)`: the shortest decimal that reads back as the
/// same float32; among the shortest the nearest to the exact value, a tie to the even digit.
pub fn float_r(value: f32) -> Result<String, ProtocolError> {
    require(value.is_finite(), "nonfinite")?;
    let sign = if value.is_sign_negative() { "-" } else { "" };
    let value = value.abs();
    if value == 0.0 {
        return Ok(format!("{sign}0"));
    }
    // A float32 has at most 112 significant decimal digits, so this spelling is exact.
    let exact = format!("{:.120e}", f64::from(value));
    let (mantissa, exponent) = exact.split_once('e').ok_or(ProtocolError("float"))?;
    let exponent: i32 = exponent.parse().map_err(|_| ProtocolError("float"))?;
    let exact: Vec<u8> = mantissa.bytes().filter(u8::is_ascii_digit).collect();

    for n in 1..=MAX_DIGITS {
        let floor = exact[..n]
            .iter()
            .fold(0u64, |acc, d| acc * 10 + u64::from(d - b'0'));
        let power = exponent - n as i32 + 1;
        // The interval of decimals that read back as `value` is narrower below a power of two,
        // so both neighbours are tried: the nearer one can miss while the other fits.
        let reads_back = |digits: u64| {
            format!("{digits}e{power}")
                .parse::<f32>()
                .is_ok_and(|parsed| parsed.to_bits() == value.to_bits())
        };
        let rest = &exact[n..];
        let above_half = rest[0].cmp(&b'5').then_with(|| {
            if rest[1..].iter().any(|d| *d != b'0') {
                std::cmp::Ordering::Greater
            } else {
                std::cmp::Ordering::Equal
            }
        });
        let ceil_is_nearer = match above_half {
            std::cmp::Ordering::Less => false,
            std::cmp::Ordering::Greater => true,
            std::cmp::Ordering::Equal => floor % 2 == 1,
        };
        let order = if ceil_is_nearer {
            [floor + 1, floor]
        } else {
            [floor, floor + 1]
        };
        if let Some(chosen) = order.into_iter().find(|d| reads_back(*d)) {
            let digits = chosen.to_string();
            // Rounding up can carry into the next decade.
            let exponent = exponent + digits.len() as i32 - n as i32;
            return Ok(spell(sign, digits.trim_end_matches('0'), exponent));
        }
    }
    Err(ProtocolError("float"))
}

/// Places the significant digits of `d.ddd * 10^k` in fixed or exponent notation.
fn spell(sign: &str, digits: &str, k: i32) -> String {
    if k >= 9 || k <= -5 {
        let (first, rest) = digits.split_at(1);
        let point = if rest.is_empty() { "" } else { "." };
        let direction = if k < 0 { '-' } else { '+' };
        return format!("{sign}{first}{point}{rest}E{direction}{:02}", k.abs());
    }
    if k < 0 {
        return format!("{sign}0.{}{digits}", "0".repeat((-k - 1) as usize));
    }
    let point = k as usize + 1;
    if point >= digits.len() {
        format!("{sign}{digits}{}", "0".repeat(point - digits.len()))
    } else {
        let (whole, fraction) = digits.split_at(point);
        format!("{sign}{whole}.{fraction}")
    }
}

/// The path, and with parameters `|name=value,...` in ordinal name order.
pub fn canonical_key(path: &str, params: &[(&str, f32)]) -> Result<String, ProtocolError> {
    // Rust's White_Space set is .NET's `Char.IsWhiteSpace`.
    require(!path.chars().all(char::is_whitespace), "path")?;
    require(!path.contains('|'), "path")?;
    let mut sorted = params.to_vec();
    // Names are ASCII, so byte order is UTF-16 code unit order.
    sorted.sort_by_key(|(name, _)| *name);
    for (name, _) in &sorted {
        let plain = |c: u8| (0x20..=0x7e).contains(&c) && !b"=,|".contains(&c);
        require(!name.is_empty() && name.bytes().all(plain), "name")?;
    }
    require(sorted.windows(2).all(|w| w[0].0 != w[1].0), "name")?;
    let mut key = path.to_owned();
    for (index, (name, value)) in sorted.iter().enumerate() {
        key.push(if index == 0 { '|' } else { ',' });
        key.push_str(name);
        key.push('=');
        key.push_str(&float_r(*value)?);
    }
    require(key.len() <= KEY_MAX_BYTES, "key-length")?;
    Ok(key)
}

/// Hashes an already canonical key, behind schema byte 1.
pub fn key_id(key: &str) -> Result<KeyId, ProtocolError> {
    require(!key.is_empty() && key.len() <= KEY_MAX_BYTES, "key-length")?;
    let hash = Sha256::new().chain_update([1]).chain_update(key).finalize();
    let mut id = [0; 16];
    id.copy_from_slice(&hash[..16]);
    Ok(Hex(id))
}
