/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.  All rights reserved.
 *
 * documentdb_gateway_core/src/processor/process.rs
 *
 *-------------------------------------------------------------------------
 */

use crate::{
    context::{ConnectionContext, RequestContext},
    error::{DocumentDBError, ErrorCode, Result},
    explain,
    postgres::PgDataClient,
    processor::{
        constant, cursor, data_description, data_management, indexing, ismaster, list_commands,
        roles, server_status, session, transaction, users,
    },
    requests::RequestType,
    responses::Response,
};

#[expect(
    clippy::too_many_lines,
    reason = "complex logic that would lose clarity if split"
)]
/// # Errors
///
/// Returns an error if the operation fails.
#[cfg_attr(
    feature = "request-tracing",
    tracing::instrument(
        name = "gateway.process_request",
        skip_all,
        fields(
            db.operation.name = %request_context.request_type(),
        )
    )
)]
pub async fn process_request(
    request_context: &RequestContext<'_>,
    connection_context: &mut ConnectionContext,
    pg_data_client: &impl PgDataClient,
) -> Result<Response> {
    let dynamic_config = connection_context.dynamic_configuration();

    transaction::handle(request_context, connection_context, pg_data_client).await?;

    let result = match request_context.execution_request_type() {
        RequestType::Aggregate => {
            data_management::process_aggregate(request_context, connection_context, pg_data_client)
                .await
        }
        RequestType::BuildInfo => Ok(constant::process_build_info(&dynamic_config)),
        RequestType::CollStats => {
            data_management::process_coll_stats(request_context, connection_context, pg_data_client)
                .await
        }
        RequestType::Compact => {
            data_management::process_compact(request_context, connection_context, pg_data_client)
                .await
        }
        RequestType::ConnectionStatus => {
            if dynamic_config.enable_connection_status() {
                users::process_connection_status(
                    request_context,
                    connection_context,
                    pg_data_client,
                )
                .await
            } else {
                Ok(constant::process_connection_status())
            }
        }
        RequestType::Count => {
            data_management::process_count(request_context, connection_context, pg_data_client)
                .await
        }
        RequestType::Create => {
            data_description::process_create(request_context, connection_context, pg_data_client)
                .await
        }
        RequestType::CreateIndex | RequestType::CreateIndexes => {
            indexing::process_create_indexes(
                request_context,
                connection_context,
                dynamic_config.as_ref(),
                pg_data_client,
            )
            .await
        }
        RequestType::CreateSearchIndexes => {
            indexing::process_create_search_indexes(
                request_context,
                connection_context,
                dynamic_config.as_ref(),
                pg_data_client,
            )
            .await
        }
        RequestType::Delete => {
            data_management::process_delete(
                request_context,
                connection_context,
                &dynamic_config,
                pg_data_client,
                dynamic_config.enable_write_procedures(),
            )
            .await
        }
        RequestType::Distinct => {
            data_management::process_distinct(request_context, connection_context, pg_data_client)
                .await
        }
        RequestType::Drop => {
            data_description::process_drop_collection(
                request_context,
                connection_context,
                &dynamic_config,
                pg_data_client,
            )
            .await
        }
        RequestType::DropDatabase => {
            data_description::process_drop_database(
                request_context,
                connection_context,
                &dynamic_config,
                pg_data_client,
            )
            .await
        }
        RequestType::Explain => {
            explain::process_explain(request_context, None, connection_context, pg_data_client)
                .await
        }
        RequestType::Find => {
            data_management::process_find(request_context, connection_context, pg_data_client).await
        }
        RequestType::FindAndModify => {
            data_management::process_find_and_modify(
                request_context,
                connection_context,
                pg_data_client,
            )
            .await
        }
        RequestType::GetCmdLineOpts => Ok(constant::process_get_cmd_line_opts()),
        RequestType::GetDefaultRWConcern => constant::process_get_rw_concern(request_context),
        RequestType::GetLog => Ok(constant::process_get_log()),
        RequestType::GetMore => {
            cursor::process_get_more(request_context, connection_context, pg_data_client).await
        }
        RequestType::Hello => ismaster::process(
            request_context,
            "isWritablePrimary",
            connection_context,
            &dynamic_config,
        ),
        RequestType::HostInfo => constant::process_host_info(),
        RequestType::Insert => {
            data_management::process_insert(
                request_context,
                connection_context,
                pg_data_client,
                dynamic_config.enable_write_procedures(),
                dynamic_config.enable_write_procedures_with_batch_commit(),
            )
            .await
        }
        RequestType::Isdbgrid => Ok(constant::process_is_db_grid(connection_context)),
        RequestType::IsMaster => ismaster::process(
            request_context,
            "ismaster",
            connection_context,
            &dynamic_config,
        ),
        RequestType::ListCollections => {
            data_management::process_list_collections(
                request_context,
                connection_context,
                pg_data_client,
            )
            .await
        }
        RequestType::ListDatabases => {
            data_management::process_list_databases(
                request_context,
                connection_context,
                pg_data_client,
            )
            .await
        }
        RequestType::ListIndexes => {
            indexing::process_list_indexes(request_context, connection_context, pg_data_client)
                .await
        }
        RequestType::Ping
        | RequestType::PlanCacheClear
        | RequestType::PlanCacheClearFilters
        | RequestType::PlanCacheSetFilter
        | RequestType::RefreshSessions
        | RequestType::KillAllSessionsByPattern
        | RequestType::EnableSharding => Ok(constant::ok_response()),
        RequestType::KillAllSessions => {
            session::kill_all_sessions(request_context, connection_context, pg_data_client).await
        }
        RequestType::PlanCacheListFilters => Ok(constant::plan_cache_list_filters_response()),
        RequestType::SaslContinue | RequestType::SaslStart | RequestType::Logout => Err(
            DocumentDBError::internal_error("Command should have been handled by Auth".to_owned()),
        ),
        RequestType::Update => {
            data_management::process_update(
                request_context,
                connection_context,
                pg_data_client,
                dynamic_config.enable_write_procedures(),
                dynamic_config.enable_write_procedures_with_batch_commit(),
            )
            .await
        }
        RequestType::Validate => {
            data_management::process_validate(request_context, connection_context, pg_data_client)
                .await
        }
        RequestType::ServerStatus => {
            if dynamic_config.enable_server_status_command() {
                Ok(server_status::process(
                    request_context,
                    connection_context,
                    &dynamic_config,
                ))
            } else {
                Err(DocumentDBError::documentdb_error(
                    ErrorCode::CommandNotSupported,
                    format!(
                        "Command '{}' not supported.",
                        request_context.request_type().to_command_str()
                    ),
                ))
            }
        }
        RequestType::DropIndexes => {
            indexing::process_drop_indexes(request_context, connection_context, pg_data_client)
                .await
        }
        RequestType::ShardCollection => {
            data_description::process_shard_collection(
                request_context,
                connection_context,
                false,
                pg_data_client,
            )
            .await
        }
        RequestType::ReIndex => {
            indexing::process_reindex(request_context, connection_context, pg_data_client).await
        }
        RequestType::CurrentOp => {
            data_management::process_current_op(request_context, connection_context, pg_data_client)
                .await
        }
        RequestType::KillOp => {
            data_management::process_kill_op(request_context, connection_context, pg_data_client)
                .await
        }
        RequestType::CollMod => {
            data_description::process_coll_mod(request_context, connection_context, pg_data_client)
                .await
        }
        RequestType::GetParameter => {
            data_management::process_get_parameter(
                request_context,
                connection_context,
                pg_data_client,
            )
            .await
        }
        RequestType::CustomAction => {
            pg_data_client
                .execute_custom_action(request_context, connection_context)
                .await
        }
        RequestType::KillCursors => {
            cursor::process_kill_cursors(request_context, connection_context, pg_data_client).await
        }
        RequestType::DbStats => {
            data_management::process_db_stats(request_context, connection_context, pg_data_client)
                .await
        }
        RequestType::RenameCollection => {
            data_description::process_rename_collection(
                request_context,
                connection_context,
                pg_data_client,
            )
            .await
        }
        RequestType::PrepareTransaction => constant::process_prepare_transaction(),
        RequestType::CommitTransaction => {
            transaction::process_commit(connection_context, request_context.activity_id).await
        }
        RequestType::AbortTransaction => {
            transaction::process_abort(connection_context, request_context.activity_id).await
        }
        RequestType::ListCommands => Ok(list_commands::process(dynamic_config.as_ref())),
        RequestType::EndSessions | RequestType::KillSessions => {
            session::end_or_kill_sessions(request_context, connection_context, pg_data_client).await
        }
        RequestType::ReshardCollection => {
            data_description::process_shard_collection(
                request_context,
                connection_context,
                true,
                pg_data_client,
            )
            .await
        }
        RequestType::WhatsMyUri => Ok(constant::process_whats_my_uri()),
        RequestType::CreateUser => {
            users::process_create_user(request_context, connection_context, pg_data_client).await
        }
        RequestType::DropUser => {
            users::process_drop_user(request_context, connection_context, pg_data_client).await
        }
        RequestType::UpdateUser => {
            users::process_update_user(request_context, connection_context, pg_data_client).await
        }
        RequestType::UsersInfo => {
            users::process_users_info(request_context, connection_context, pg_data_client).await
        }
        RequestType::CreateRole => {
            roles::process_create_role(request_context, connection_context, pg_data_client).await
        }
        RequestType::UpdateRole => {
            roles::process_update_role(request_context, connection_context, pg_data_client).await
        }
        RequestType::DropRole => {
            roles::process_drop_role(request_context, connection_context, pg_data_client).await
        }
        RequestType::RolesInfo => {
            roles::process_roles_info(request_context, connection_context, pg_data_client).await
        }
        RequestType::GrantRolesToRole => {
            roles::process_grant_roles_to_role(request_context, connection_context, pg_data_client)
                .await
        }
        RequestType::GrantPrivilegesToRole => {
            roles::process_grant_privileges_to_role(
                request_context,
                connection_context,
                pg_data_client,
            )
            .await
        }
        RequestType::GrantRolesToUser => {
            users::process_grant_roles_to_user(request_context, connection_context, pg_data_client)
                .await
        }
        RequestType::RevokeRolesFromRole => {
            roles::process_revoke_roles_from_role(
                request_context,
                connection_context,
                pg_data_client,
            )
            .await
        }
        RequestType::RevokePrivilegesFromRole => {
            roles::process_revoke_privileges_from_role(
                request_context,
                connection_context,
                pg_data_client,
            )
            .await
        }
        RequestType::RevokeRolesFromUser => {
            users::process_revoke_roles_from_user(
                request_context,
                connection_context,
                pg_data_client,
            )
            .await
        }
        RequestType::UnshardCollection => {
            data_description::process_unshard_collection(
                request_context,
                connection_context,
                pg_data_client,
            )
            .await
        }
        RequestType::GetShardMap => {
            data_description::process_get_shard_map(
                request_context,
                connection_context,
                pg_data_client,
            )
            .await
        }
        RequestType::ListShards => {
            data_description::process_list_shards(
                request_context,
                connection_context,
                pg_data_client,
            )
            .await
        }
        RequestType::BalancerStart => {
            data_description::process_balancer_start(
                request_context,
                connection_context,
                pg_data_client,
            )
            .await
        }
        RequestType::BalancerStatus => {
            data_description::process_balancer_status(
                request_context,
                connection_context,
                pg_data_client,
            )
            .await
        }
        RequestType::BalancerStop => {
            data_description::process_balancer_stop(
                request_context,
                connection_context,
                pg_data_client,
            )
            .await
        }
        RequestType::MoveCollection => {
            data_description::process_move_collection(
                request_context,
                connection_context,
                pg_data_client,
            )
            .await
        }
        _ => Err(DocumentDBError::documentdb_error(
            ErrorCode::CommandNotSupported,
            format!(
                "Command '{}' not supported.",
                request_context.request_type().to_command_str()
            ),
        )),
    };

    if connection_context.transaction.is_some() {
        match &result {
            // In the case of write conflict, we need to abort the transaction.
            Err(error) if error.error_code() == ErrorCode::WriteConflict => {
                transaction::process_abort(connection_context, request_context.activity_id).await?;
            }
            // In the case of failures with aggregate/find, we need to abort the transaction.
            Err(_)
                if matches!(
                    request_context.request_type(),
                    RequestType::Find | RequestType::Aggregate
                ) =>
            {
                transaction::process_abort(connection_context, request_context.activity_id).await?;
            }
            _ => {}
        }
    }

    result
}

#[cfg(test)]
mod tests {
    use std::{sync::Arc, time::Duration};

    use bson::{rawdoc, spec::BinarySubtype, Binary, RawArrayBuf, RawDocumentBuf, Timestamp};

    use super::*;
    use crate::{
        auth::UserAuthState,
        context::{Cursor, CursorId},
        postgres::DocumentDBDataClient,
        protocol::{op_query, reader},
        requests::request_tracker::RequestTracker,
        security::principal::Principal,
        testing::{test_connection_context, TestDynamicConfiguration},
    };

    async fn connection(config: Arc<TestDynamicConfiguration>) -> ConnectionContext {
        let mut context = test_connection_context(false, config, None).await;
        context.set_user(UserAuthState::authenticated(
            "TEST",
            Principal::new("caller", 1),
            None,
            None,
        ));
        context
    }

    async fn execute(
        connection: &mut ConnectionContext,
        document: &RawDocumentBuf,
    ) -> Result<Response> {
        let config = connection.dynamic_configuration();
        let request = reader::parse_cmd(
            document,
            None,
            config.enable_read_concern_validation(),
            config.enable_write_concern_validation(),
        )?;
        let tracker = RequestTracker::new();
        let context = RequestContext::new("validation-guards-test", &request, &tracker);
        let client = DocumentDBDataClient::new_unauthorized(&connection.service_context)?;
        process_request(&context, connection, &client).await
    }

    #[tokio::test]
    async fn custom_action_is_forwarded_without_action_value_validation() {
        let config = Arc::new(TestDynamicConfiguration::default());
        let mut connection = connection(config).await;
        for document in [
            rawdoc! { "customAction": "arbitraryAction", "$db": "admin" },
            rawdoc! { "customAction": 42, "$db": "admin" },
        ] {
            let error = execute(&mut connection, &document)
                .await
                .expect_err("the test client has no authorized connection");
            assert!(
                error
                    .error_message_internal()
                    .unwrap_or_default()
                    .contains("unauthorized data client"),
                "custom actions must reach the data client: {error:?}"
            );
        }
    }

    #[tokio::test]
    async fn read_concern_flag_controls_request_parsing() {
        let config = Arc::new(TestDynamicConfiguration::default());
        let mut connection = connection(Arc::clone(&config)).await;
        let command = rawdoc! {
            "ping": 1, "$db": "admin", "readConcern": { "level": "UNKNOWN" },
        };
        assert_eq!(
            execute(&mut connection, &command)
                .await
                .expect_err("strict readConcern by default")
                .error_code(),
            ErrorCode::BadValue
        );

        let null_command = rawdoc! {
            "ping": 1, "$db": "admin", "readConcern": null,
        };
        execute(&mut connection, &null_command)
            .await
            .expect("null readConcern with default configuration");

        let timestamp_command = rawdoc! {
            "ping": 1, "$db": "admin",
            "readConcern": { "afterClusterTime": Timestamp { time: 1, increment: 1 } },
        };
        execute(&mut connection, &timestamp_command)
            .await
            .expect("valid afterClusterTime with default configuration");
        for enabled in [true, false, true] {
            config.set_bool("enable_read_concern_validation", enabled);
            let result = execute(&mut connection, &command).await;
            if enabled {
                assert_eq!(
                    result.expect_err("invalid readConcern").error_code(),
                    ErrorCode::BadValue
                );
            } else {
                result.expect("legacy readConcern");
            }
            execute(&mut connection, &timestamp_command)
                .await
                .expect("valid afterClusterTime");
            execute(&mut connection, &null_command)
                .await
                .expect("null readConcern with explicit configuration");
        }
    }

    #[tokio::test]
    async fn bson_type_flag_controls_get_parameter_validation() {
        let config = Arc::new(TestDynamicConfiguration::default());
        let mut connection = connection(Arc::clone(&config)).await;
        let command = rawdoc! {
            "getParameter": { "setAt": 42 }, "$db": "testdb",
        };
        for enabled in [true, false, true] {
            config.set_bool("enable_bson_type_argument_validation", enabled);
            let error = execute(&mut connection, &command)
                .await
                .expect_err("invalid request");
            assert_eq!(
                error.error_code(),
                if enabled {
                    ErrorCode::TypeMismatch
                } else {
                    ErrorCode::Unauthorized
                }
            );
        }
    }

    #[tokio::test]
    async fn get_more_flag_controls_argument_validation() {
        let config = Arc::new(TestDynamicConfiguration::default());
        let mut connection = connection(Arc::clone(&config)).await;
        let command = rawdoc! {
            "getMore": 1_i64, "collection": "items", "batchSize": -1, "$db": "testdb",
        };
        for enabled in [true, false, true] {
            config.set_bool("enable_getmore_argument_validation", enabled);
            let error = execute(&mut connection, &command)
                .await
                .expect_err("invalid request");
            assert_eq!(
                error.error_code(),
                if enabled {
                    ErrorCode::BadValue
                } else {
                    ErrorCode::CursorNotFound
                }
            );
        }
    }

    #[tokio::test]
    async fn session_flag_controls_end_and_kill_sessions_validation() {
        let config = Arc::new(TestDynamicConfiguration::default());
        let mut connection = connection(Arc::clone(&config)).await;
        for name in ["endSessions", "killSessions"] {
            let mut command = RawDocumentBuf::new();
            let mut sessions = RawArrayBuf::new();
            sessions.push(rawdoc! {
                "id": Binary { subtype: BinarySubtype::Uuid, bytes: vec![0; 16] },
                "extra": 1,
            });
            command.append(name, sessions);
            command.append("$db", "admin");
            for enabled in [true, false, true] {
                config.set_bool("enable_session_argument_validation", enabled);
                let result = execute(&mut connection, &command).await;
                if enabled {
                    assert_eq!(
                        result.expect_err("unknown field").error_code(),
                        ErrorCode::UnknownBsonField
                    );
                } else {
                    result.expect("legacy session parsing");
                }
            }
        }
    }

    #[tokio::test]
    async fn server_status_flag_controls_dispatch() {
        let config = Arc::new(TestDynamicConfiguration::default());
        let mut connection = connection(Arc::clone(&config)).await;
        let command = rawdoc! { "serverStatus": 1, "$db": "admin" };
        for enabled in [true, false, true] {
            config.set_bool("enable_server_status_command", enabled);
            let result = execute(&mut connection, &command).await;
            if enabled {
                let document = result.expect("serverStatus").as_json().expect("response");
                assert!(document.contains_key("uptime"));
            } else {
                assert_eq!(
                    result.expect_err("disabled").error_code(),
                    ErrorCode::CommandNotSupported
                );
            }
        }
    }

    #[tokio::test]
    async fn kill_all_sessions_executes_with_validation_enabled_or_disabled() {
        let config = Arc::new(TestDynamicConfiguration::default());
        let mut connection = connection(Arc::clone(&config)).await;
        let caller = connection.user().principal().expect("caller").clone();
        let other = Principal::new("other", 2);
        for enabled in [true, false] {
            config.set_bool("enable_session_argument_validation", enabled);
            for (id, owner) in [(1, &caller), (2, &other)] {
                connection.add_cursor(
                    None,
                    Cursor {
                        cursor_id: CursorId::new(id),
                        continuation: RawDocumentBuf::new(),
                    },
                    "testdb",
                    "items",
                    Duration::from_mins(10),
                    None,
                    None,
                    owner,
                );
            }
            let command = if enabled {
                rawdoc! { "killAllSessions": [{ "user": "caller", "db": "admin" }], "$db": "admin" }
            } else {
                rawdoc! { "killAllSessions": [{ "user": "caller", "db": "admin", "extra": 1 }], "$db": "admin" }
            };
            // The data client has no backend pool; invalidation must still complete
            // when best-effort backend cursor cleanup cannot run.
            execute(&mut connection, &command)
                .await
                .expect("session termination");
            assert!(connection.get_cursor_ref(1, &caller).is_none());
            assert!(connection.get_cursor_ref(2, &other).is_some());
        }
    }

    #[tokio::test]
    async fn kill_all_sessions_strict_validation_rejects_unknown_fields() {
        let config = Arc::new(TestDynamicConfiguration::default());
        let mut connection = connection(config).await;
        let command = rawdoc! {
            "killAllSessions": [{ "user": "caller", "db": "admin", "extra": 1 }],
            "$db": "admin",
        };
        assert_eq!(
            execute(&mut connection, &command)
                .await
                .expect_err("unknown field")
                .error_code(),
            ErrorCode::UnknownBsonField
        );
    }

    #[tokio::test]
    async fn kill_all_sessions_disabled_validation_preserves_authorization() {
        let config = Arc::new(TestDynamicConfiguration::default());
        config.set_bool("enable_session_argument_validation", false);
        let mut connection = connection(config).await;
        let other = Principal::new("other", 2);
        connection.add_cursor(
            None,
            Cursor {
                cursor_id: CursorId::new(2),
                continuation: RawDocumentBuf::new(),
            },
            "testdb",
            "items",
            Duration::from_mins(10),
            None,
            None,
            &other,
        );
        for command in [
            rawdoc! { "killAllSessions": [], "$db": "admin" },
            rawdoc! { "killAllSessions": [{ "user": "other", "db": "admin" }], "$db": "admin" },
        ] {
            // Authorization cannot be established without a backend connection.
            // It must fail before removing another principal's cursors.
            execute(&mut connection, &command)
                .await
                .expect_err("authorization unavailable");
            assert!(connection.get_cursor_ref(2, &other).is_some());
        }
    }

    #[tokio::test]
    async fn get_last_error_is_not_supported_for_each_wire_spelling_and_opcode() {
        let config = Arc::new(TestDynamicConfiguration::default());
        let mut connection = connection(config).await;
        let client = DocumentDBDataClient::new_unauthorized(&connection.service_context)
            .expect("test client should be created");

        for name in ["getLastError", "getlasterror"] {
            let mut op_msg_command = RawDocumentBuf::new();
            op_msg_command.append(name, 1);
            op_msg_command.append("$db", "admin");
            let op_msg_request = reader::parse_cmd(&op_msg_command, None, true, true)
                .expect("OP_MSG command should parse");

            let mut op_query_command = RawDocumentBuf::new();
            op_query_command.append(name, 1);
            let mut op_query_message = Vec::new();
            op_query_message.extend_from_slice(&0_u32.to_le_bytes());
            op_query_message.extend_from_slice(b"admin.$cmd\0");
            op_query_message.extend_from_slice(&0_i32.to_le_bytes());
            op_query_message.extend_from_slice(&(-1_i32).to_le_bytes());
            op_query_message.extend_from_slice(op_query_command.as_bytes());
            let op_query_request = op_query::parse_query(&op_query_message, true, true)
                .expect("OP_QUERY command should parse");

            for request in [&op_msg_request, &op_query_request] {
                assert_eq!(request.request_type(), RequestType::GetLastError);
                let tracker = RequestTracker::new();
                let context = RequestContext::new("get-last-error-test", request, &tracker);
                let error = process_request(&context, &mut connection, &client)
                    .await
                    .expect_err("getLastError is not supported");
                assert_eq!(error.error_code(), ErrorCode::CommandNotSupported, "{name}");
                assert_eq!(
                    error.error_message_user(),
                    "Command 'getLastError' not supported.",
                    "{name}"
                );
            }
        }
    }

    #[tokio::test]
    async fn coll_stats_requires_the_canonical_collection_field() {
        let config = Arc::new(TestDynamicConfiguration::default());
        let mut connection = connection(config).await;

        let error = execute(
            &mut connection,
            &rawdoc! { "collstats": "orders", "$db": "testdb" },
        )
        .await
        .expect_err("lowercase spelling has no collection field");
        assert_eq!(error.error_code(), ErrorCode::BadValue);
        assert_eq!(
            error.error_message_user(),
            "Required element collStats missing."
        );

        let error = execute(
            &mut connection,
            &rawdoc! { "collstats": "orders", "scale": "large", "$db": "testdb" },
        )
        .await
        .expect_err("invalid scale");
        assert_ne!(
            error.error_message_user(),
            "Required element collStats missing.",
            "scale is validated before the collection field"
        );

        let error = execute(
            &mut connection,
            &rawdoc! { "collStats": 1, "$db": "testdb" },
        )
        .await
        .expect_err("non-string collection name");
        assert_eq!(error.error_code(), ErrorCode::InvalidNamespace);

        let error = execute(
            &mut connection,
            &rawdoc! { "collStats": "orders", "$db": "testdb" },
        )
        .await
        .expect_err("the test client has no authorized connection");
        assert!(
            error
                .error_message_internal()
                .unwrap_or_default()
                .contains("unauthorized data client"),
            "canonical collStats must reach the data client: {error:?}"
        );
    }
}
