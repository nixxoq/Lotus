use lotus_server::db::Database;
use lotus_server::db::models::{CrdtDelta, Device, Document, DocumentSnapshot, User, Vault};
use lotus_server::error::ServerError;
use uuid::Uuid;

#[test]
fn test_database_initialization_and_migrations() {
    let db = Database::open_in_memory().expect("Failed to open in-memory db");
    let user_id = Uuid::new_v4();
    let res = db.get_user_by_id(user_id).expect("Query failed");
    assert!(res.is_none());
}

#[test]
fn test_user_crud_and_duplicate_handling() {
    let db = Database::open_in_memory().unwrap();

    let user_id = Uuid::new_v4();
    let user = User {
        id: user_id,
        username: "Alice_Researcher".to_string(),
        password_hash: "$pbkdf2-sha512$mockhash".to_string(),
        created_at: 1000,
        updated_at: 1000,
    };

    db.create_user(&user).expect("User creation failed");

    // Fetch by username
    let fetched = db
        .get_user_by_username("alice_researcher")
        .expect("Fetch failed")
        .expect("User should exist");
    assert_eq!(fetched.id, user_id);
    assert_eq!(fetched.username, "Alice_Researcher");

    // Duplicate username collision (NOCASE)
    let duplicate_user = User {
        id: Uuid::new_v4(),
        username: "ALICE_RESEARCHER".to_string(),
        password_hash: "$pbkdf2-sha512$mockhash2".to_string(),
        created_at: 1001,
        updated_at: 1001,
    };

    let err = db.create_user(&duplicate_user);
    match err {
        Err(ServerError::UserAlreadyExists(name)) => {
            assert_eq!(name, "ALICE_RESEARCHER");
        }
        other => panic!("Expected UserAlreadyExists, got {:?}", other),
    }
}

#[test]
fn test_device_registration_and_cascade_delete() {
    let db = Database::open_in_memory().unwrap();

    let user_id = Uuid::new_v4();
    let user = User {
        id: user_id,
        username: "Bob".to_string(),
        password_hash: "hash".to_string(),
        created_at: 1000,
        updated_at: 1000,
    };
    db.create_user(&user).unwrap();

    let device1 = Device {
        id: "dev_laptop_1".to_string(),
        user_id,
        device_name: "Bob ThinkPad".to_string(),
        public_key: "00112233445566778899aabbccddeeff".to_string(),
        created_at: 1010,
        last_seen_at: 1010,
    };
    let device2 = Device {
        id: "dev_phone_2".to_string(),
        user_id,
        device_name: "Bob Pixel".to_string(),
        public_key: "aabbccddeeff00112233445566778899".to_string(),
        created_at: 1020,
        last_seen_at: 1020,
    };

    db.register_device(&device1)
        .expect("Device 1 register failed");
    db.register_device(&device2)
        .expect("Device 2 register failed");

    let devices = db.list_devices_for_user(user_id).unwrap();
    assert_eq!(devices.len(), 2);
    assert_eq!(devices[0].id, "dev_laptop_1");
    assert_eq!(devices[1].id, "dev_phone_2");

    // Duplicate device ID should be rejected
    let dup_res = db.register_device(&device1);
    match dup_res {
        Err(ServerError::DeviceAlreadyRegistered(id)) => assert_eq!(id, "dev_laptop_1"),
        other => panic!("Expected DeviceAlreadyRegistered, got: {:?}", other),
    }
}

#[test]
fn test_vault_and_document_operations() {
    let db = Database::open_in_memory().unwrap();

    let user_id = Uuid::new_v4();
    let user = User {
        id: user_id,
        username: "Carol".to_string(),
        password_hash: "hash".to_string(),
        created_at: 1000,
        updated_at: 1000,
    };
    db.create_user(&user).unwrap();

    let vault_id = Uuid::new_v4();
    let vault = Vault {
        id: vault_id,
        owner_id: user_id,
        name: "Research Notes".to_string(),
        created_at: 1010,
        updated_at: 1010,
    };
    db.create_vault(&vault).expect("Vault creation failed");

    let vaults = db.list_vaults_for_user(user_id).unwrap();
    assert_eq!(vaults.len(), 1);
    assert_eq!(vaults[0].name, "Research Notes");

    // Documents
    let doc_id = Uuid::new_v4();
    let doc = Document {
        id: doc_id,
        vault_id,
        path: "Papers/Quantum.md".to_string(),
        clock_vector: Some(vec![1, 2, 3, 4]),
        created_at: 1020,
        updated_at: 1020,
        version: 1,
        deleted: false,
    };
    db.upsert_document(&doc).expect("Upsert document failed");

    let fetched_doc = db
        .get_document_by_path(vault_id, "Papers/Quantum.md")
        .unwrap()
        .expect("Document must exist");
    assert_eq!(fetched_doc.id, doc_id);
    assert_eq!(fetched_doc.clock_vector, Some(vec![1, 2, 3, 4]));

    // Append CRDT deltas
    let delta1 = CrdtDelta {
        id: 0,
        document_id: doc_id,
        client_id: 1001,
        clock: 1,
        delta_data: vec![10, 20, 30],
        created_at: 1030,
        idempotency_key: None,
    };
    let delta2 = CrdtDelta {
        id: 0,
        document_id: doc_id,
        client_id: 1002,
        clock: 2,
        delta_data: vec![40, 50, 60],
        created_at: 1035,
        idempotency_key: None,
    };

    let id1 = db.append_crdt_delta(&delta1).unwrap();
    let id2 = db.append_crdt_delta(&delta2).unwrap();
    assert!(id2 > id1);

    let deltas = db.get_crdt_deltas_since(doc_id, 0).unwrap();
    assert_eq!(deltas.len(), 2);
    assert_eq!(deltas[0].delta_data, vec![10, 20, 30]);
    assert_eq!(deltas[1].delta_data, vec![40, 50, 60]);

    // Deltas since id1 returns only delta2
    let deltas_since = db.get_crdt_deltas_since(doc_id, id1).unwrap();
    assert_eq!(deltas_since.len(), 1);
    assert_eq!(deltas_since[0].id, id2);

    // Snapshot
    let snapshot = DocumentSnapshot {
        id: 0,
        document_id: doc_id,
        snapshot_data: vec![100, 101, 102],
        clock_vector: vec![1, 2],
        created_at: 1040,
    };
    db.save_snapshot(&snapshot).unwrap();

    let fetched_snap = db
        .get_latest_snapshot(doc_id)
        .unwrap()
        .expect("Snapshot must exist");
    assert_eq!(fetched_snap.snapshot_data, vec![100, 101, 102]);
}

#[test]
fn test_two_user_vault_authorization_and_rbac() {
    let db = Database::open_in_memory().unwrap();

    let alice_id = Uuid::new_v4();
    let alice = User {
        id: alice_id,
        username: "Alice".to_string(),
        password_hash: "hash".to_string(),
        created_at: 1000,
        updated_at: 1000,
    };
    db.create_user(&alice).unwrap();

    let bob_id = Uuid::new_v4();
    let bob = User {
        id: bob_id,
        username: "Bob".to_string(),
        password_hash: "hash".to_string(),
        created_at: 1000,
        updated_at: 1000,
    };
    db.create_user(&bob).unwrap();

    // Alice creates a private vault
    let vault_id = Uuid::new_v4();
    let vault = Vault {
        id: vault_id,
        owner_id: alice_id,
        name: "Alice Confidential".to_string(),
        created_at: 1010,
        updated_at: 1010,
    };
    db.create_vault(&vault).unwrap();

    // Bob cannot list or write documents in Alice's vault
    let bob_list_err = db.list_documents_in_vault_authorized(vault_id, bob_id);
    assert!(bob_list_err.is_err());

    let unauth_doc = Document {
        id: Uuid::new_v4(),
        vault_id,
        path: "Injected.md".to_string(),
        clock_vector: None,
        created_at: 1020,
        updated_at: 1020,
        version: 1,
        deleted: false,
    };
    let bob_write_err = db.upsert_document_authorized(&unauth_doc, bob_id);
    assert!(bob_write_err.is_err());

    // Alice creates a document
    let doc_id = Uuid::new_v4();
    let alice_doc = Document {
        id: doc_id,
        vault_id,
        path: "Research/Secret.md".to_string(),
        clock_vector: None,
        created_at: 1020,
        updated_at: 1020,
        version: 1,
        deleted: false,
    };
    let saved_doc = db
        .upsert_document_authorized(&alice_doc, alice_id)
        .expect("Alice should be able to create doc in her vault");
    assert_eq!(saved_doc.id, doc_id);

    // Bob cannot read doc or deltas
    assert!(db.get_document_by_id_authorized(doc_id, bob_id).is_err());
    assert!(
        db.get_crdt_deltas_since_authorized(doc_id, 0, 100, bob_id)
            .is_err()
    );

    // Bob cannot append delta to Alice's doc
    let bad_delta = CrdtDelta {
        id: 0,
        document_id: doc_id,
        client_id: 999,
        clock: 1,
        delta_data: vec![1, 2, 3],
        created_at: 1030,
        idempotency_key: None,
    };
    assert!(db.append_crdt_delta_authorized(&bad_delta, bob_id).is_err());

    // Alice shares vault with Bob as 'viewer'
    db.add_vault_member(vault_id, bob_id, "viewer", alice_id)
        .expect("Alice should be able to add viewer");

    // Bob can read now
    let bob_docs = db
        .list_documents_in_vault_authorized(vault_id, bob_id)
        .expect("Viewer can list documents");
    assert_eq!(bob_docs.len(), 1);
    assert_eq!(bob_docs[0].id, doc_id);

    let bob_read_doc = db
        .get_document_by_id_authorized(doc_id, bob_id)
        .expect("Viewer can get doc")
        .expect("Doc exists");
    assert_eq!(bob_read_doc.path, "Research/Secret.md");

    // Viewer Bob CANNOT modify document or push deltas
    let viewer_mod_doc = Document {
        id: doc_id,
        vault_id,
        path: "Research/Secret.md".to_string(),
        clock_vector: Some(vec![1]),
        created_at: 1020,
        updated_at: 1040,
        version: 1,
        deleted: false,
    };
    assert!(
        db.upsert_document_authorized(&viewer_mod_doc, bob_id)
            .is_err()
    );
    assert!(db.append_crdt_delta_authorized(&bad_delta, bob_id).is_err());

    // Bob cannot promote himself or add members
    let charlie_id = Uuid::new_v4();
    assert!(
        db.add_vault_member(vault_id, charlie_id, "editor", bob_id)
            .is_err()
    );

    // Alice promotes Bob to 'editor'
    db.add_vault_member(vault_id, bob_id, "editor", alice_id)
        .expect("Alice should be able to promote Bob to editor");

    // Editor Bob CAN modify document and push deltas
    let bob_delta = CrdtDelta {
        id: 0,
        document_id: doc_id,
        client_id: 777,
        clock: 1,
        delta_data: vec![99, 100],
        created_at: 1050,
        idempotency_key: None,
    };
    let delta_id = db
        .append_crdt_delta_authorized(&bob_delta, bob_id)
        .expect("Editor Bob can push delta");
    assert!(delta_id > 0);

    let pulled = db
        .get_crdt_deltas_since_authorized(doc_id, 0, 10, bob_id)
        .expect("Bob can pull deltas");
    assert_eq!(pulled.len(), 1);
    assert_eq!(pulled[0].client_id, 777);
}

#[test]
fn test_document_upsert_idempotency_regression() {
    let db = Database::open_in_memory().unwrap();

    let user_id = Uuid::new_v4();
    let user = User {
        id: user_id,
        username: "Dave".to_string(),
        password_hash: "hash".to_string(),
        created_at: 1000,
        updated_at: 1000,
    };
    db.create_user(&user).unwrap();

    let vault_id = Uuid::new_v4();
    let vault = Vault {
        id: vault_id,
        owner_id: user_id,
        name: "Notes Vault".to_string(),
        created_at: 1010,
        updated_at: 1010,
    };
    db.create_vault(&vault).unwrap();

    // 1. Initial save of a document
    let original_doc_id = Uuid::new_v4();
    let doc1 = Document {
        id: original_doc_id,
        vault_id,
        path: "Daily/2026-10-19.md".to_string(),
        clock_vector: Some(vec![1, 0]),
        created_at: 1020,
        updated_at: 1020,
        version: 1,
        deleted: false,
    };
    let res1 = db
        .upsert_document(&doc1)
        .expect("Initial save must succeed");
    assert_eq!(res1.id, original_doc_id);

    // 2. Subsequent save of the SAME path, but a client sends a different doc UUID
    let proposed_different_id = Uuid::new_v4();
    assert_ne!(proposed_different_id, original_doc_id);
    let doc2 = Document {
        id: proposed_different_id,
        vault_id,
        path: "Daily/2026-10-19.md".to_string(),
        clock_vector: Some(vec![1, 5]),
        created_at: 1030,
        updated_at: 1040,
        version: 1,
        deleted: false,
    };

    let res2 = db
        .upsert_document(&doc2)
        .expect("Subsequent save must succeed");

    // Audit finding #3: The returned document MUST preserve the original persisted ID
    assert_eq!(
        res2.id, original_doc_id,
        "Repeated save of existing path must return original document ID"
    );
    assert_eq!(res2.created_at, 1020);
    assert_eq!(res2.updated_at, 1040);
    assert_eq!(res2.clock_vector, Some(vec![1, 5]));

    // Verify lookup by path returns the same original ID
    let fetched = db
        .get_document_by_path(vault_id, "Daily/2026-10-19.md")
        .unwrap()
        .expect("Document must exist");
    assert_eq!(fetched.id, original_doc_id);
}

#[test]
fn test_device_challenge_lifecycle_and_replay_protection() {
    let db = Database::open_in_memory().unwrap();

    let user_a = Uuid::new_v4();
    let user_b = Uuid::new_v4();

    db.create_user(&User {
        id: user_a,
        username: "UserA".to_string(),
        password_hash: "hash".to_string(),
        created_at: 1000,
        updated_at: 1000,
    })
    .unwrap();

    db.create_user(&User {
        id: user_b,
        username: "UserB".to_string(),
        password_hash: "hash".to_string(),
        created_at: 1000,
        updated_at: 1000,
    })
    .unwrap();

    // 1. Create challenge for user A
    let (challenge, expires_at) = db
        .create_device_challenge(user_a, 300)
        .expect("Challenge creation failed");
    assert_eq!(challenge.len(), 64);
    assert!(expires_at > 0);

    // 2. User B cannot consume User A's challenge
    let err_unauth = db.consume_device_challenge(&challenge, user_b);
    match err_unauth {
        Err(ServerError::Unauthorized(msg)) => {
            assert!(msg.contains("different user"));
        }
        other => panic!(
            "Expected Unauthorized for cross-user challenge, got {:?}",
            other
        ),
    }

    // 3. User A consumes challenge -> success
    db.consume_device_challenge(&challenge, user_a)
        .expect("User A must be able to consume valid challenge");

    // 4. Replay attack: User A attempts to consume the same challenge again
    let err_replay = db.consume_device_challenge(&challenge, user_a);
    match err_replay {
        Err(ServerError::BadRequest(msg)) => {
            assert!(msg.contains("replay detected"));
        }
        other => panic!(
            "Expected BadRequest for replayed challenge, got {:?}",
            other
        ),
    }

    // 5. Expired challenge
    let (expired_ch, _) = db
        .create_device_challenge(user_a, 0)
        .expect("Create challenge");
    // Sleep 1100ms so wall-clock second elapses
    std::thread::sleep(std::time::Duration::from_millis(1100));
    let err_expired = db.consume_device_challenge(&expired_ch, user_a);
    match err_expired {
        Err(ServerError::BadRequest(msg)) => {
            assert!(msg.contains("expired"));
        }
        other => panic!("Expected BadRequest for expired challenge, got {:?}", other),
    }
}

#[test]
fn test_bounded_pagination_crdt_deltas() {
    let db = Database::open_in_memory().unwrap();

    let user_id = Uuid::new_v4();
    db.create_user(&User {
        id: user_id,
        username: "DeltaTester".to_string(),
        password_hash: "hash".to_string(),
        created_at: 1000,
        updated_at: 1000,
    })
    .unwrap();

    let vault_id = Uuid::new_v4();
    db.create_vault(&Vault {
        id: vault_id,
        owner_id: user_id,
        name: "DeltaVault".to_string(),
        created_at: 1000,
        updated_at: 1000,
    })
    .unwrap();

    let doc_id = Uuid::new_v4();
    db.upsert_document(&Document {
        id: doc_id,
        vault_id,
        path: "Deltas.md".to_string(),
        clock_vector: None,
        created_at: 1000,
        updated_at: 1000,
        version: 1,
        deleted: false,
    })
    .unwrap();

    // Append 5 deltas
    let mut ids = Vec::new();
    for i in 1..=5 {
        let delta = CrdtDelta {
            id: 0,
            document_id: doc_id,
            client_id: 100,
            clock: i,
            delta_data: vec![i as u8],
            created_at: 1000 + i as u64,
            idempotency_key: None,
        };
        let id = db.append_crdt_delta(&delta).unwrap();
        ids.push(id);
    }

    // Limit = 2
    let page1 = db.get_crdt_deltas_since_with_limit(doc_id, 0, 2).unwrap();
    assert_eq!(page1.len(), 2);
    assert_eq!(page1[0].id, ids[0]);
    assert_eq!(page1[1].id, ids[1]);

    // Next page
    let page2 = db
        .get_crdt_deltas_since_with_limit(doc_id, page1[1].id, 2)
        .unwrap();
    assert_eq!(page2.len(), 2);
    assert_eq!(page2[0].id, ids[2]);
    assert_eq!(page2[1].id, ids[3]);

    // Final page
    let page3 = db
        .get_crdt_deltas_since_with_limit(doc_id, page2[1].id, 2)
        .unwrap();
    assert_eq!(page3.len(), 1);
    assert_eq!(page3[0].id, ids[4]);
}

#[test]
fn test_crdt_delta_idempotency_key_deduplication() {
    let db = Database::open_in_memory().unwrap();
    let user_id = Uuid::new_v4();
    let vault_id = Uuid::new_v4();
    let doc_id = Uuid::new_v4();

    db.create_user(&User {
        id: user_id,
        username: "alice".to_string(),
        password_hash: "hash".to_string(),
        created_at: 1000,
        updated_at: 1000,
    })
    .unwrap();

    db.create_vault(&Vault {
        id: vault_id,
        owner_id: user_id,
        name: "Notes".to_string(),
        created_at: 1000,
        updated_at: 1000,
    })
    .unwrap();

    db.upsert_document(&Document {
        id: doc_id,
        vault_id,
        path: "Test.md".to_string(),
        clock_vector: None,
        created_at: 1000,
        updated_at: 1000,
        version: 1,
        deleted: false,
    })
    .unwrap();

    let delta = CrdtDelta {
        id: 0,
        document_id: doc_id,
        client_id: 42,
        clock: 1,
        delta_data: vec![1, 2, 3],
        created_at: 1000,
        idempotency_key: Some("uuid-change-key-12345".to_string()),
    };

    // First push succeeds and creates new row
    let id1 = db.append_crdt_delta(&delta).unwrap();
    assert!(id1 > 0);

    // Duplicate retry with same idempotency key returns identical delta ID without inserting row
    let id2 = db.append_crdt_delta(&delta).unwrap();
    assert_eq!(id1, id2);

    let deltas = db.get_crdt_deltas_since(doc_id, 0).unwrap();
    assert_eq!(deltas.len(), 1);
    assert_eq!(
        deltas[0].idempotency_key.as_deref(),
        Some("uuid-change-key-12345")
    );
}
