/*-------------------------------------------------------------------------
 * Copyright (c) Microsoft Corporation.  All rights reserved.
 *
 * documentdb_gateway_core/src/telemetry/client_info.rs
 *
 *-------------------------------------------------------------------------
 */

use std::fmt;

use bson::raw::{RawDocument, RawDocumentBuf};

use crate::protocol::bson_scanner;

/// Largest value kept for one client metadata field. The handshake limits the
/// whole `client` document to 512 bytes, so no conforming field is longer;
/// longer values are cut so the cached user agent stays small.
const MAX_CLIENT_FIELD_BYTES: usize = 512;

/// Represents metadata about a client connecting to the server.
///
/// This struct contains optional fields for application, driver, and operating system information:
/// - `application_name`: Name of the client application.
/// - `driver_name`: Name of the driver.
/// - `driver_version`: Version of the driver.
/// - `os_type`: Type of operating system (e.g., "Linux").
/// - `os_name`: Name of the operating system (e.g., "Ubuntu").
/// - `os_architecture`: Architecture of the operating system (e.g., "`x86_64`").
/// - `os_version`: Version of the operating system (e.g., "22.04").
///
/// All fields are optional and may be `None` if not present in the source document.
#[derive(Debug, Default, Clone)]
pub struct ClientInformation {
    application_name: Option<String>,
    driver_name: Option<String>,
    driver_version: Option<String>,
    os_type: Option<String>,
    os_name: Option<String>,
    os_architecture: Option<String>,
    os_version: Option<String>,
}

impl ClientInformation {
    #[must_use]
    pub fn parse_from_client_document(doc: &RawDocument) -> Self {
        let mut client_information = Self::default();
        let mut application_seen = false;
        let mut driver_seen = false;
        let mut os_seen = false;

        let _ = bson_scanner::scan_document(doc.as_bytes(), |field| {
            match field.name() {
                b"application" if !application_seen => {
                    application_seen = true;
                    if let Some(doc_bytes) = field.as_embedded_document_bytes() {
                        let [application_name] = extract_string_fields(doc_bytes, [b"name"]);
                        client_information.application_name = application_name;
                    }
                }
                b"driver" if !driver_seen => {
                    driver_seen = true;
                    if let Some(doc_bytes) = field.as_embedded_document_bytes() {
                        let [driver_name, driver_version] =
                            extract_string_fields(doc_bytes, [b"name", b"version"]);
                        client_information.driver_name = driver_name;
                        client_information.driver_version = driver_version;
                    }
                }
                b"os" if !os_seen => {
                    os_seen = true;
                    if let Some(doc_bytes) = field.as_embedded_document_bytes() {
                        let [os_type, os_name, os_architecture, os_version] = extract_string_fields(
                            doc_bytes,
                            [b"type", b"name", b"architecture", b"version"],
                        );
                        client_information.os_type = os_type;
                        client_information.os_name = os_name;
                        client_information.os_architecture = os_architecture;
                        client_information.os_version = os_version;
                    }
                }
                _ => {}
            }

            Ok(())
        });

        client_information
    }
}

/// Copies at most `MAX_CLIENT_FIELD_BYTES` of `value`, cut on a character boundary.
fn bounded_field(value: &str) -> String {
    value[..value.floor_char_boundary(MAX_CLIENT_FIELD_BYTES)].to_owned()
}

fn extract_string_fields<const N: usize>(
    doc_bytes: &[u8],
    field_names: [&[u8]; N],
) -> [Option<String>; N] {
    let mut values: [Option<String>; N] = std::array::from_fn(|_| None);
    let mut seen = [false; N];

    let _ = bson_scanner::scan_document(doc_bytes, |field| {
        for (index, field_name) in field_names.iter().enumerate() {
            if !seen[index] && field.name() == *field_name {
                seen[index] = true;
                values[index] = field.as_str().map(bounded_field);
                break;
            }
        }

        Ok(())
    });

    values
}

impl fmt::Display for ClientInformation {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let client_info: [Option<&str>; 7] = [
            self.application_name.as_deref(),
            self.driver_name.as_deref(),
            self.driver_version.as_deref(),
            self.os_type.as_deref(),
            self.os_name.as_deref(),
            self.os_architecture.as_deref(),
            self.os_version.as_deref(),
        ];

        let client_info_in_string = serde_json::to_string(&client_info).map_err(|error| {
            tracing::error!("Failed to serialize client information: {error}");
            fmt::Error
        })?;
        f.write_str(&client_info_in_string)
    }
}

/// Formats optional handshake client metadata as the telemetry user agent.
///
/// Returns the seven well-known fields (`application.name`, `driver.name`,
/// `driver.version`, `os.type`, `os.name`, `os.architecture`, `os.version`)
/// as a JSON array, with `null` for fields that are missing or not strings,
/// for example `["app","driver","1.0","Linux",null,"x86_64",null]`. Other
/// fields are ignored. Returns an empty string when there is no metadata.
#[must_use]
pub fn parse_client_info(client_information: Option<&RawDocumentBuf>) -> String {
    client_information.map_or_else(String::new, |client_information| {
        ClientInformation::parse_from_client_document(client_information).to_string()
    })
}

#[cfg(test)]
mod tests {
    use bson::doc;

    use super::*;

    fn make_raw_doc(doc: &bson::Document) -> RawDocumentBuf {
        RawDocumentBuf::from_document(doc).expect("Failed to convert Document to RawDocumentBuf")
    }

    fn string_element(field_name: &str, value: &str) -> Vec<u8> {
        let string_len = value.len() + 1;
        let mut element = Vec::with_capacity(1 + field_name.len() + 1 + 4 + string_len);
        element.push(0x02);
        element.extend_from_slice(field_name.as_bytes());
        element.push(0);
        element.extend_from_slice(
            &i32::try_from(string_len)
                .expect("test string length should fit into i32")
                .to_le_bytes(),
        );
        element.extend_from_slice(value.as_bytes());
        element.push(0);
        element
    }

    fn document_element(field_name: &str, document: &RawDocumentBuf) -> Vec<u8> {
        let mut element = Vec::with_capacity(1 + field_name.len() + 1 + document.as_bytes().len());
        element.push(0x03);
        element.extend_from_slice(field_name.as_bytes());
        element.push(0);
        element.extend_from_slice(document.as_bytes());
        element
    }

    fn raw_document_from_elements(elements: &[Vec<u8>]) -> RawDocumentBuf {
        let size = std::mem::size_of::<i32>() + elements.iter().map(Vec::len).sum::<usize>() + 1;
        let mut bytes = Vec::with_capacity(size);
        bytes.extend_from_slice(
            &i32::try_from(size)
                .expect("test document size should fit into i32")
                .to_le_bytes(),
        );
        for element in elements {
            bytes.extend_from_slice(element);
        }
        bytes.push(0);

        RawDocumentBuf::from_bytes(bytes).expect("test document should be valid raw BSON")
    }

    #[test]
    fn test_parse_client_info_all_fields() {
        let doc = doc! {
            "application": { "name": "MyApp" },
            "driver": { "name": "test-driver", "version": "1.2.3" },
            "os": {
                "type": "Linux",
                "name": "Ubuntu",
                "architecture": "x86_64",
                "version": "22.04"
            }
        };
        let raw = make_raw_doc(&doc);
        let result = parse_client_info(Some(&raw));
        assert_eq!(
            result,
            serde_json::to_string(&[
                Some("MyApp"),
                Some("test-driver"),
                Some("1.2.3"),
                Some("Linux"),
                Some("Ubuntu"),
                Some("x86_64"),
                Some("22.04")
            ])
            .unwrap()
        );
    }

    #[test]
    fn test_parse_client_info_missing_fields() {
        let doc = doc! {
            "application": { "name": "MyApp" },
            "driver": { "name": "test-driver" },
            "os": { "type": "Linux" }
        };
        let raw = make_raw_doc(&doc);
        let result = parse_client_info(Some(&raw));
        assert_eq!(
            result,
            serde_json::to_string(&[
                Some("MyApp"),
                Some("test-driver"),
                None,
                Some("Linux"),
                None,
                None,
                None
            ])
            .unwrap()
        );
    }

    #[test]
    fn test_parse_client_info_none() {
        let result = parse_client_info(None);
        assert_eq!(result, "");
    }

    #[test]
    fn test_parse_client_info_empty_document() {
        let doc = doc! {};
        let raw = make_raw_doc(&doc);
        let result = parse_client_info(Some(&raw));
        assert_eq!(result, serde_json::to_string(&[None::<&str>; 7]).unwrap());
    }

    #[test]
    fn test_parse_client_info_partial_os() {
        let doc = doc! {
            "os": { "name": "Ubuntu", "version": "22.04" }
        };
        let raw = make_raw_doc(&doc);
        let result = parse_client_info(Some(&raw));
        assert_eq!(
            result,
            serde_json::to_string(&[None, None, None, None, Some("Ubuntu"), None, Some("22.04")])
                .unwrap()
        );
    }

    #[test]
    fn test_parse_client_info_with_unknown_schema() {
        let doc = doc! {
            "user_agent": "Mozilla/5.0 (compatible; Nmap Scripting Engine; https://nmap.org/book/nse.html)"
        };
        let raw = make_raw_doc(&doc);
        let result = parse_client_info(Some(&raw));
        assert_eq!(result, serde_json::to_string(&[None::<&str>; 7]).unwrap());
    }

    #[test]
    fn test_parse_client_info_keeps_first_duplicate_subdocument_semantics() {
        let first_driver = make_raw_doc(&doc! { "name": "first-driver" });
        let second_driver = make_raw_doc(&doc! { "name": "second-driver", "version": "2.0" });
        let raw = raw_document_from_elements(&[
            document_element("driver", &first_driver),
            document_element("driver", &second_driver),
        ]);

        let result = parse_client_info(Some(&raw));

        assert_eq!(
            result,
            serde_json::to_string(&[None, Some("first-driver"), None, None, None, None, None])
                .unwrap()
        );
    }

    #[test]
    fn test_parse_client_info_wrong_type_first_subdocument_is_ignored() {
        let driver = make_raw_doc(&doc! { "name": "ignored-driver" });
        let raw = raw_document_from_elements(&[
            string_element("driver", "wrong-type"),
            document_element("driver", &driver),
        ]);

        let result = parse_client_info(Some(&raw));

        assert_eq!(result, serde_json::to_string(&[None::<&str>; 7]).unwrap());
    }

    #[test]
    fn test_parse_client_info_deeply_nested_unknown_schema_is_not_traversed() {
        // The removed raw-document fallback converted this recursively and
        // overflowed the stack.
        let depth = 100_000_usize;
        let mut bytes = Vec::with_capacity(depth * 8 + 5);
        for level in 0..depth {
            let length = i32::try_from(5 + 8 * (depth - level)).unwrap();
            bytes.extend_from_slice(&length.to_le_bytes());
            bytes.extend_from_slice(&[0x03, b'a', 0]);
        }
        bytes.extend_from_slice(&[5, 0, 0, 0, 0]);
        bytes.extend(std::iter::repeat_n(0_u8, depth));
        let raw = RawDocumentBuf::from_bytes(bytes).unwrap();

        assert_eq!(
            parse_client_info(Some(&raw)),
            serde_json::to_string(&[None::<&str>; 7]).unwrap()
        );
    }

    #[test]
    fn test_parse_client_info_bounds_oversized_fields() {
        // Control characters expand six-fold when serialized, so an unbounded
        // field could grow the cached user agent far past the handshake size.
        let oversized = "\u{1}".repeat(240_000);
        let multibyte = "\u{e9}".repeat(400);
        let doc = doc! {
            "application": { "name": &oversized },
            "driver": { "name": &multibyte, "version": "1.0" },
        };
        let raw = make_raw_doc(&doc);

        let result = parse_client_info(Some(&raw));

        let fields: Vec<Option<String>> = serde_json::from_str(&result).unwrap();
        assert_eq!(
            fields[0].as_deref(),
            Some(&oversized[..MAX_CLIENT_FIELD_BYTES])
        );
        assert_eq!(
            fields[1].as_deref(),
            Some(&multibyte[..MAX_CLIENT_FIELD_BYTES])
        );
        assert_eq!(fields[2].as_deref(), Some("1.0"));
        assert!(result.len() <= 7 * (MAX_CLIENT_FIELD_BYTES * 6 + 3) + 2);
    }
}
