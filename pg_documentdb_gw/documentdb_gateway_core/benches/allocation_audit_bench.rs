// Copyright (c) Microsoft Corporation.
// Licensed under the MIT License.
//
// documentdb_gateway_core/benches/allocation_audit_bench.rs
#![allow(clippy::expect_used, reason = "benchmarking code")]
#![allow(clippy::unwrap_used, reason = "benchmarking code")]

use std::{
    alloc::{GlobalAlloc, Layout, System},
    hint::black_box,
    sync::atomic::{AtomicBool, AtomicU64, Ordering},
};

use bson::{rawdoc, RawDocument, RawDocumentBuf};
use bytes::Bytes;
use criterion::{
    criterion_group, criterion_main, measurement::WallTime, BenchmarkGroup, BenchmarkId, Criterion,
};
use documentdb_gateway_core::{
    protocol::{bson_text, opcode::OpCode, reader},
    requests::{RequestMessage, RequestObservation, RequestType},
    telemetry::client_info,
};

#[derive(Debug)]
struct CountingAllocator;

#[derive(Clone, Copy, Debug)]
struct AllocationSnapshot {
    allocations: u64,
    allocated_bytes: u64,
    reallocations: u64,
    deallocations: u64,
}

#[global_allocator]
static GLOBAL_ALLOCATOR: CountingAllocator = CountingAllocator;

static TRACK_ALLOCATIONS: AtomicBool = AtomicBool::new(false);
static ALLOCATION_COUNT: AtomicU64 = AtomicU64::new(0);
static ALLOCATED_BYTES: AtomicU64 = AtomicU64::new(0);
static REALLOCATION_COUNT: AtomicU64 = AtomicU64::new(0);
static DEALLOCATION_COUNT: AtomicU64 = AtomicU64::new(0);

// SAFETY: This allocator delegates all allocation operations to `System` and only records atomic
// counters before forwarding the original pointer/layout arguments unchanged.
unsafe impl GlobalAlloc for CountingAllocator {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        if TRACK_ALLOCATIONS.load(Ordering::Relaxed) {
            ALLOCATION_COUNT.fetch_add(1, Ordering::Relaxed);
            ALLOCATED_BYTES.fetch_add(
                u64::try_from(layout.size()).unwrap_or(u64::MAX),
                Ordering::Relaxed,
            );
        }

        // SAFETY: Delegates to the system allocator with the same layout supplied by the caller.
        unsafe { System.alloc(layout) }
    }

    unsafe fn dealloc(&self, ptr: *mut u8, layout: Layout) {
        if TRACK_ALLOCATIONS.load(Ordering::Relaxed) {
            DEALLOCATION_COUNT.fetch_add(1, Ordering::Relaxed);
        }

        // SAFETY: Delegates to the system allocator with the pointer/layout pair supplied by the caller.
        unsafe { System.dealloc(ptr, layout) };
    }

    unsafe fn realloc(&self, ptr: *mut u8, layout: Layout, new_size: usize) -> *mut u8 {
        if TRACK_ALLOCATIONS.load(Ordering::Relaxed) {
            REALLOCATION_COUNT.fetch_add(1, Ordering::Relaxed);
            ALLOCATED_BYTES.fetch_add(
                u64::try_from(new_size).unwrap_or(u64::MAX),
                Ordering::Relaxed,
            );
        }

        // SAFETY: Delegates to the system allocator with the pointer/layout/new-size values supplied by the caller.
        unsafe { System.realloc(ptr, layout, new_size) }
    }
}

impl AllocationSnapshot {
    fn capture() -> Self {
        Self {
            allocations: ALLOCATION_COUNT.load(Ordering::Relaxed),
            allocated_bytes: ALLOCATED_BYTES.load(Ordering::Relaxed),
            reallocations: REALLOCATION_COUNT.load(Ordering::Relaxed),
            deallocations: DEALLOCATION_COUNT.load(Ordering::Relaxed),
        }
    }

    fn label(self) -> String {
        format!(
            "allocs_{}_bytes_{}_reallocs_{}_deallocs_{}",
            self.allocations, self.allocated_bytes, self.reallocations, self.deallocations
        )
    }
}

fn measure_allocations<F, R>(f: &mut F) -> AllocationSnapshot
where
    F: FnMut() -> R,
{
    ALLOCATION_COUNT.store(0, Ordering::Relaxed);
    ALLOCATED_BYTES.store(0, Ordering::Relaxed);
    REALLOCATION_COUNT.store(0, Ordering::Relaxed);
    DEALLOCATION_COUNT.store(0, Ordering::Relaxed);

    TRACK_ALLOCATIONS.store(true, Ordering::Relaxed);
    let _ = black_box(f());
    TRACK_ALLOCATIONS.store(false, Ordering::Relaxed);

    AllocationSnapshot::capture()
}

fn bench_case<F, R>(group: &mut BenchmarkGroup<'_, WallTime>, name: &str, mut f: F)
where
    F: FnMut() -> R,
{
    let allocation_snapshot = measure_allocations(&mut f);
    let allocation_label = allocation_snapshot.label();

    group.bench_function(BenchmarkId::new(name, allocation_label), |b| {
        b.iter(|| black_box(f()));
    });
}

fn document_section(document: &RawDocumentBuf) -> Vec<u8> {
    let mut bytes = Vec::with_capacity(1 + document.as_bytes().len());
    bytes.push(0);
    bytes.extend_from_slice(document.as_bytes());
    bytes
}

fn op_msg_message(request_id: i32, flags: u32, sections: &[Vec<u8>]) -> RequestMessage {
    let sections_len = sections.iter().map(Vec::len).sum::<usize>();
    let mut body = Vec::with_capacity(std::mem::size_of::<u32>() + sections_len);
    body.extend_from_slice(&flags.to_le_bytes());
    for section in sections {
        body.extend_from_slice(section);
    }

    RequestMessage::new(Bytes::from(body), OpCode::Msg, request_id, 0)
}

#[expect(
    deprecated,
    reason = "OP_QUERY is still supported for legacy clients and testing"
)]
fn op_query_message(request_id: i32, namespace: &str, command: &RawDocumentBuf) -> RequestMessage {
    let mut body = Vec::with_capacity(
        std::mem::size_of::<u32>()
            + namespace.len()
            + 1
            + (2 * std::mem::size_of::<u32>())
            + command.as_bytes().len(),
    );
    body.extend_from_slice(&0_u32.to_le_bytes());
    body.extend_from_slice(namespace.as_bytes());
    body.push(0);
    body.extend_from_slice(&0_u32.to_le_bytes());
    body.extend_from_slice(&1_u32.to_le_bytes());
    body.extend_from_slice(command.as_bytes());

    RequestMessage::new(Bytes::from(body), OpCode::Query, request_id, 0)
}

fn test_document(id: i32) -> Vec<u8> {
    rawdoc! {
        "_id": id,
        "name": "test document with some payload data",
        "value": 42_i64,
        "nested": { "a": 1, "b": "hello" },
    }
    .into_bytes()
}

#[expect(
    deprecated,
    reason = "OP_INSERT is still supported for legacy clients and testing"
)]
fn op_insert_message(doc_count: usize) -> RequestMessage {
    let mut request = Vec::new();
    request.extend_from_slice(&0_i32.to_le_bytes());
    request.extend_from_slice(b"testdb.mycoll\0");
    for index in 0..doc_count {
        request.extend_from_slice(&test_document(i32::try_from(index).unwrap_or(i32::MAX)));
    }

    RequestMessage::new(request.into(), OpCode::Insert, 1, 0)
}

fn strict_request_summary(message: &RequestMessage) -> (RequestType, usize, bool) {
    let mut requires_response = true;
    let request = reader::parse_request(message, &mut requires_response, true, true).unwrap();
    (
        request.request_type(),
        request.db().len(),
        requires_response,
    )
}

fn bench_allocation_audit(c: &mut Criterion) {
    let find_command = rawdoc! {
        "find": "users",
        "$db": "myapp",
        "filter": { "age": { "$gt": 21 } },
    };
    let invalid_common_command = rawdoc! {
        "ping": 1_i32,
        "$db": 7_i32,
    };
    let client_metadata = rawdoc! {
        "application": { "name": "bench-app" },
        "driver": { "name": "bench-driver", "version": "1.0" },
        "os": { "type": "Linux", "name": "Linux", "architecture": "x86_64", "version": "6" },
    };
    let create_user_command = rawdoc! {
        "createUser": "alice",
        "$db": "admin",
        "pwd": "secret",
    };

    let op_msg_find = op_msg_message(100, 0, &[document_section(&find_command)]);
    let op_msg_invalid_common =
        op_msg_message(101, 0, &[document_section(&invalid_common_command)]);
    let op_query_existing_db = op_query_message(
        200,
        "wiredb.$cmd",
        &rawdoc! { "find": "users", "$db": "bodydb" },
    );
    let op_query_missing_db = op_query_message(201, "wiredb.$cmd", &rawdoc! { "find": "users" });
    let op_query_invalid_db =
        op_query_message(202, "wiredb.$cmd", &rawdoc! { "ping": 1_i32, "$db": true });
    let op_insert_100 = op_insert_message(100);
    let create_user_request = reader::parse_cmd(create_user_command.as_ref(), None, true, true)
        .expect("createUser should parse");

    let mut group = c.benchmark_group("allocation_audit");

    bench_case(&mut group, "op_msg_find_strict", || {
        let mut requires_response = true;
        let request =
            reader::parse_request(&op_msg_find, &mut requires_response, true, true).unwrap();
        black_box((request.request_type(), requires_response))
    });

    bench_case(&mut group, "op_msg_invalid_common_preview", || {
        let mut requires_response = true;
        let preview =
            reader::parse_request_payload(&op_msg_invalid_common, &mut requires_response).unwrap();
        black_box((
            preview.request_type(),
            preview.db_hint().map(str::len),
            requires_response,
        ))
    });

    bench_case(&mut group, "op_query_existing_db", || {
        black_box(strict_request_summary(&op_query_existing_db))
    });

    bench_case(&mut group, "op_query_missing_db", || {
        black_box(strict_request_summary(&op_query_missing_db))
    });

    bench_case(&mut group, "op_query_invalid_db_preview", || {
        let mut requires_response = true;
        let preview =
            reader::parse_request_payload(&op_query_invalid_db, &mut requires_response).unwrap();
        black_box((
            preview.request_type(),
            preview.db_hint().map(str::len),
            requires_response,
        ))
    });

    bench_case(&mut group, "op_insert_100_docs", || {
        black_box(strict_request_summary(&op_insert_100))
    });

    bench_case(&mut group, "client_metadata", || {
        let info = client_info::parse_client_info(Some(&client_metadata));
        black_box(info.len())
    });

    bench_case(&mut group, "user_management_check", || {
        let observation = RequestObservation::strict(&create_user_request);
        black_box((
            observation.request_type(),
            observation.is_create_or_update_user(),
        ))
    });

    group.finish();
}

/// Text budget for these benchmarks, about the size of a 2 KB log field.
const DIAGNOSTIC_TEXT_BUDGET: usize = 2046;

/// Command shapes for the bounded text renderer: a typical command, one large
/// string value, many top-level fields, and deep nesting.
fn bounded_text_fixtures() -> Vec<(&'static str, Vec<u8>)> {
    let small = rawdoc! {
        "find": "users",
        "$db": "myapp",
        "filter": { "age": { "$gt": 21 }, "tags": ["a", "b"] },
        "limit": 10_i32,
    };
    let large_string = rawdoc! { "insert": "users", "payload": "x".repeat(1024 * 1024) };
    let mut many_fields = RawDocumentBuf::new();
    for index in 0..10_000_i32 {
        many_fields.append(format!("field{index}"), index);
    }
    vec![
        ("small_command", small.into_bytes()),
        ("one_mb_string", large_string.into_bytes()),
        ("ten_thousand_fields", many_fields.into_bytes()),
    ]
}

/// Builds `depth` levels of single-field document nesting.
fn nested_document_bytes(depth: usize) -> Vec<u8> {
    let mut bytes = Vec::with_capacity(depth * 8 + 5);
    for level in 0..depth {
        let length = i32::try_from(5 + 8 * (depth - level)).expect("length fits");
        bytes.extend_from_slice(&length.to_le_bytes());
        bytes.extend_from_slice(&[0x03, b'a', 0]);
    }
    bytes.extend_from_slice(&[5, 0, 0, 0, 0]);
    bytes.extend(std::iter::repeat_n(0_u8, depth));
    bytes
}

/// The previous telemetry path: convert to an owned document, render all of
/// it, then cut to the budget.
fn render_via_owned_document(bytes: &[u8]) -> String {
    let document = bson::Document::try_from(RawDocument::from_bytes(bytes).expect("valid"))
        .expect("document should convert");
    let mut text = document.to_string();
    text.truncate(text.floor_char_boundary(DIAGNOSTIC_TEXT_BUDGET));
    text
}
fn bench_bounded_text_allocations(c: &mut Criterion) {
    let mut group = c.benchmark_group("allocation_audit_bounded_text");

    for (name, bytes) in bounded_text_fixtures() {
        bench_case(&mut group, &format!("owned_document_{name}"), || {
            render_via_owned_document(&bytes)
        });
        bench_case(&mut group, &format!("render_bounded_{name}"), || {
            bson_text::render_bounded_document(&bytes, DIAGNOSTIC_TEXT_BUDGET).expect("render")
        });
    }

    let nested = nested_document_bytes(100_000);
    bench_case(&mut group, "render_bounded_nested_100k", || {
        bson_text::render_bounded_document(&nested, DIAGNOSTIC_TEXT_BUDGET).expect("render")
    });

    group.finish();
}

criterion_group!(
    benches,
    bench_allocation_audit,
    bench_bounded_text_allocations
);
criterion_main!(benches);
