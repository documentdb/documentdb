// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.
//
// documentdb_gateway_core/src/service/connection_loop/response_policy.rs

use crate::{context::ConnectionContext, protocol, requests::RequestMessage};

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(super) struct ResponsePolicy {
    requires_response: bool,
}

impl ResponsePolicy {
    #[must_use]
    pub(super) const fn respond() -> Self {
        Self {
            requires_response: true,
        }
    }

    #[cfg(test)]
    #[must_use]
    pub(super) const fn no_response() -> Self {
        Self {
            requires_response: false,
        }
    }

    #[must_use]
    pub(super) fn from_parsed_message(message: &RequestMessage) -> Self {
        Self {
            requires_response: protocol::reader::requires_response_from_parsed_message(message)
                .unwrap_or(true),
        }
    }

    /// Returns the policy recorded on the connection for the request being
    /// handled. Routers may clear it while handling the request to suppress
    /// the reply.
    #[must_use]
    pub(super) const fn from_connection(connection_context: &ConnectionContext) -> Self {
        Self {
            requires_response: connection_context.requires_response,
        }
    }

    #[must_use]
    pub(super) const fn requires_response(self) -> bool {
        self.requires_response
    }

    pub(super) const fn set_requires_response(&mut self, requires_response: bool) {
        self.requires_response = requires_response;
    }
}
