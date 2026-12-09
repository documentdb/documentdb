// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.

mod command;
mod manager;
pub mod query;
mod state;

pub mod scram;

pub use command::handle_authentication;
pub use manager::{
    AuthenticationFailed, AuthenticationHandler, AuthenticationManager, AuthenticationProvider,
    AuthenticationResult, AuthenticationSuccess,
};
pub use scram::get_user_oid;
pub use state::UserAuthState;

#[cfg(test)]
mod tests;

#[cfg(test)]
mod scram_executor_tests;
