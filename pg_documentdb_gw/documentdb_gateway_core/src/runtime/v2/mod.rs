// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

//! Implements the gateway runtime.

#[cfg(feature = "runtime-benchmarks")]
#[doc(hidden)]
pub mod benchmarks;
mod body;
mod connection;
mod handler;
mod listener;
mod protocol;
mod wire;

#[cfg(test)]
mod tests;

pub use listener::run_gateway;
