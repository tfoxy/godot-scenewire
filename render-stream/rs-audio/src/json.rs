//! The web client's member predicates over parsed JSON. A number is the float64 that
//! `JSON.parse` would give, so `1`, `1.0` and `1e0` are the same integer. A refused member is
//! reported by its name. Unlike `JSON.parse`, an escaped lone surrogate, a number past float64
//! and nesting beyond 128 levels are refused anywhere in a text.

use serde_json::{Map, Value};

use crate::{require, Hex, ProtocolError};

/// The largest integer a float64 counts exactly (`Number.MAX_SAFE_INTEGER`).
pub(crate) const MAX_SAFE_INTEGER: u64 = (1 << 53) - 1;

pub(crate) type Object = Map<String, Value>;

/// One JSON object of at most `max` bytes.
pub(crate) fn parse(text: &str, max: usize) -> Result<Object, ProtocolError> {
    require(text.len() <= max, "text-length")?;
    match serde_json::from_str(text) {
        Ok(Value::Object(object)) => Ok(object),
        Ok(_) => Err(ProtocolError("object")),
        Err(_) => Err(ProtocolError("json")),
    }
}

pub(crate) fn object<'a>(
    value: &'a Value,
    name: &'static str,
) -> Result<Members<'a>, ProtocolError> {
    value.as_object().map(Members).ok_or(ProtocolError(name))
}

pub(crate) fn number(value: &Value, name: &'static str) -> Result<f64, ProtocolError> {
    value
        .as_f64()
        .filter(|n| n.is_finite())
        .ok_or(ProtocolError(name))
}

#[derive(Clone, Copy)]
pub(crate) struct Members<'a>(pub &'a Object);

impl<'a> Members<'a> {
    pub fn value(self, name: &'static str) -> Result<&'a Value, ProtocolError> {
        self.0.get(name).ok_or(ProtocolError(name))
    }

    pub fn number(self, name: &'static str) -> Result<f64, ProtocolError> {
        number(self.value(name)?, name)
    }

    pub fn non_negative(self, name: &'static str) -> Result<f64, ProtocolError> {
        let n = self.number(name)?;
        require(n >= 0.0, name)?;
        Ok(n)
    }

    pub fn positive(self, name: &'static str) -> Result<f64, ProtocolError> {
        let n = self.number(name)?;
        require(n > 0.0, name)?;
        Ok(n)
    }

    pub fn integer(self, name: &'static str) -> Result<f64, ProtocolError> {
        let n = self.number(name)?;
        require(n.fract() == 0.0, name)?;
        Ok(n)
    }

    /// A safe integer from 0: every time, and every count the web client bounds.
    pub fn time(self, name: &'static str) -> Result<u64, ProtocolError> {
        let n = self.integer(name)?;
        require((0.0..=MAX_SAFE_INTEGER as f64).contains(&n), name)?;
        Ok(n as u64)
    }

    /// An integer from 1 to `u32::MAX`: voice, sample and stream ids, and take lengths.
    pub fn id(self, name: &'static str) -> Result<u32, ProtocolError> {
        let n = self.time(name)?;
        require(n > 0, name)?;
        u32::try_from(n).map_err(|_| ProtocolError(name))
    }

    /// A bus index from -1. One too large for `i64` saturates, and stays out of range.
    pub fn index(self, name: &'static str) -> Result<i64, ProtocolError> {
        let n = self.integer(name)?;
        require(n >= -1.0, name)?;
        Ok(n as i64)
    }

    pub fn str(self, name: &'static str) -> Result<&'a str, ProtocolError> {
        self.value(name)?.as_str().ok_or(ProtocolError(name))
    }

    pub fn string(self, name: &'static str) -> Result<String, ProtocolError> {
        self.str(name).map(str::to_owned)
    }

    pub fn bool(self, name: &'static str) -> Result<bool, ProtocolError> {
        self.value(name)?.as_bool().ok_or(ProtocolError(name))
    }

    pub fn hex<const N: usize>(self, name: &'static str) -> Result<Hex<N>, ProtocolError> {
        Hex::parse(self.str(name)?).ok_or(ProtocolError(name))
    }

    pub fn object(self, name: &'static str) -> Result<Members<'a>, ProtocolError> {
        object(self.value(name)?, name)
    }

    pub fn array(self, name: &'static str) -> Result<&'a [Value], ProtocolError> {
        self.value(name)?
            .as_array()
            .map(Vec::as_slice)
            .ok_or(ProtocolError(name))
    }

    /// An array whose every element `item` accepts.
    pub fn list<T>(
        self,
        name: &'static str,
        item: impl FnMut(&'a Value) -> Result<T, ProtocolError>,
    ) -> Result<Vec<T>, ProtocolError> {
        self.array(name)?.iter().map(item).collect()
    }
}
