use core_engine::*;
use std::ffi::CString;

#[test]
fn text_offsets_follow_qt_utf16_units() {
    for client_id in [None, Some(123)] {
        let doc = CoreDocument::new(client_id);
        doc.insert_text("default", 0, "Привет😀!").unwrap();
        assert_eq!(doc.get_text_length("default"), 9);
        doc.insert_text("default", 8, " мир").unwrap();
        doc.delete_text("default", 6, 2).unwrap();
        assert_eq!(doc.get_text("default"), "Привет мир!");

        let replica = CoreDocument::new(Some(124));
        replica
            .apply_update_v1(&doc.encode_update_v1(None).unwrap())
            .unwrap();
        assert_eq!(replica.get_text("default"), "Привет мир!");
        assert_eq!(replica.get_text_length("default"), 11);
    }
}

#[test]
fn invalid_utf16_offsets_return_errors_without_changing_text() {
    // SAFETY: every pointer refers to a live handle or the stated readable buffer.
    unsafe {
        let mut handle = std::ptr::null_mut();
        assert_eq!(
            core_engine_document_create(125, &mut handle),
            CoreEngineErrorCode::Ok
        );
        let text = "я😀!";
        assert_eq!(
            core_engine_document_insert_text(
                handle,
                std::ptr::null(),
                0,
                text.as_ptr().cast(),
                text.len()
            ),
            CoreEngineErrorCode::Ok
        );
        for index in [2, 5, u32::MAX] {
            assert_eq!(
                core_engine_document_insert_text(handle, std::ptr::null(), index, c"x".as_ptr(), 1),
                CoreEngineErrorCode::InvalidArgument
            );
        }
        for (index, len) in [(1, 1), (2, 1), (3, 2), (u32::MAX, 2), (4, u32::MAX)] {
            assert_eq!(
                core_engine_document_delete_text(handle, std::ptr::null(), index, len),
                CoreEngineErrorCode::InvalidArgument
            );
        }
        let mut output = CoreEngineStringBuffer::empty();
        assert_eq!(
            core_engine_document_get_text(handle, std::ptr::null(), &mut output),
            CoreEngineErrorCode::Ok
        );
        assert_eq!(
            std::slice::from_raw_parts(output.data.cast::<u8>(), output.length),
            text.as_bytes()
        );
        core_engine_string_buffer_free(&mut output);
        assert_eq!(
            core_engine_document_delete_text(handle, std::ptr::null(), 4, 0),
            CoreEngineErrorCode::Ok
        );
        assert_eq!(
            core_engine_document_destroy(handle),
            CoreEngineErrorCode::Ok
        );
    }
}

#[test]
fn malformed_update_preserves_valid_prefix_and_allows_later_updates() {
    let source = CoreDocument::new(Some(126));
    let target = CoreDocument::new(Some(127));
    source.insert_text("default", 0, "Текст😀").unwrap();
    target
        .apply_update_v1(&source.encode_update_v1(None).unwrap())
        .unwrap();
    let checkpoint = target.state_vector_v1();
    for bytes in [vec![], vec![0xff], vec![1, 0xff, 0xff]] {
        assert!(target.apply_update_v1(&bytes).is_err());
        assert_eq!(target.get_text("default"), "Текст😀");
        assert_eq!(target.state_vector_v1(), checkpoint);
    }
    source
        .insert_text("default", source.get_text_length("default"), " конец")
        .unwrap();
    target
        .apply_update_v1(&source.encode_update_v1(Some(&checkpoint)).unwrap())
        .unwrap();
    assert_eq!(target.get_text("default"), "Текст😀 конец");
}

#[test]
fn test_document_lifecycle_and_text() {
    let doc = CoreDocument::new(Some(42));
    assert_eq!(doc.client_id(), 42);

    doc.insert_text("default", 0, "Hello World")
        .expect("insert");
    assert_eq!(doc.get_text("default"), "Hello World");
    assert_eq!(doc.get_text_length("default"), 11);

    doc.insert_text("default", 5, " Beautiful").expect("insert");
    assert_eq!(doc.get_text("default"), "Hello Beautiful World");

    doc.delete_text("default", 5, 10).expect("delete");
    assert_eq!(doc.get_text("default"), "Hello World");
}

#[test]
fn test_document_convergence() {
    let doc1 = CoreDocument::new(Some(101));
    let doc2 = CoreDocument::new(Some(102));

    doc1.insert_text("default", 0, "Alice")
        .expect("doc1 insert");
    doc2.insert_text("default", 0, "Bob").expect("doc2 insert");

    let u1 = doc1.encode_update_v1(None).expect("encode u1");
    let u2 = doc2.encode_update_v1(None).expect("encode u2");

    doc1.apply_update_v1(&u2).expect("apply u2 on doc1");
    doc2.apply_update_v1(&u1).expect("apply u1 on doc2");

    assert_eq!(doc1.get_text("default"), doc2.get_text("default"));

    // Test idempotency: applying duplicate updates must not alter state
    doc1.apply_update_v1(&u2).expect("re-apply u2 on doc1");
    assert_eq!(doc1.get_text("default"), doc2.get_text("default"));
}

#[test]
fn local_undo_and_redo_preserve_concurrent_peer_text() {
    let alice = CoreDocument::new(Some(301));
    let bob = CoreDocument::new(Some(302));
    let branch = "default";
    alice.insert_text(branch, 0, "a😀b").unwrap();
    bob.apply_update_v1(&alice.encode_update_v1(None).unwrap())
        .unwrap();
    let baseline = alice.state_vector_v1();
    assert!(!alice.local_history_step(branch, false));
    assert!(!bob.local_history_step(branch, false));

    assert!(alice.apply_local_edit(branch, 1, 1, "X").is_err());
    assert_eq!(alice.get_text(branch), "a😀b");
    assert!(!alice.local_history_step(branch, false));
    alice.apply_local_edit(branch, 3, 0, "界").unwrap();
    bob.apply_local_edit(branch, 3, 0, "🧪").unwrap();
    let a = alice.encode_update_v1(Some(&baseline)).unwrap();
    let b = bob.encode_update_v1(Some(&baseline)).unwrap();
    alice.apply_update_v1(&b).unwrap();
    bob.apply_update_v1(&a).unwrap();
    assert_eq!(alice.get_text(branch), bob.get_text(branch));

    assert!(alice.local_history_step(branch, false));
    assert!(!alice.local_history_step(branch, false));
    assert_eq!(alice.get_text(branch), "a😀🧪b");
    bob.apply_update_v1(&alice.encode_update_v1(None).unwrap())
        .unwrap();
    assert_eq!(bob.get_text(branch), "a😀🧪b");

    assert!(alice.local_history_step(branch, true));
    bob.apply_update_v1(&alice.encode_update_v1(None).unwrap())
        .unwrap();
    assert!(bob.local_history_step(branch, false));
    assert_eq!(bob.get_text(branch), "a😀界b");
    alice
        .apply_update_v1(&bob.encode_update_v1(None).unwrap())
        .unwrap();
    assert_eq!(alice.get_text(branch), "a😀界b");

    // Replacing a surrogate pair is one item, even though it uses both text operations.
    alice.apply_local_edit(branch, 1, 2, "🧭").unwrap();
    assert_eq!(alice.get_text(branch), "a🧭界b");
    assert!(alice.local_history_step(branch, false));
    assert_eq!(alice.get_text(branch), "a😀界b");
}

#[test]
fn relative_utf16_anchors_survive_peer_updates_and_reject_other_branches() {
    let alice = CoreDocument::new(Some(401));
    let bob = CoreDocument::new(Some(402));
    let branch = "default";
    let empty = alice.create_text_anchor(branch, 0, false).unwrap();
    assert_eq!(bob.resolve_text_anchor(branch, &empty).unwrap(), Some(0));
    assert!(bob.resolve_text_anchor("other", &empty).unwrap().is_none());
    alice.insert_text(branch, 0, "a😀b").unwrap();
    let start = alice.create_text_anchor(branch, 0, true).unwrap();
    let right = alice.create_text_anchor(branch, 3, false).unwrap();
    let left = alice.create_text_anchor(branch, 3, true).unwrap();
    let end = alice.create_text_anchor(branch, 4, false).unwrap();
    assert!(alice.create_text_anchor(branch, 2, false).is_err());
    assert!(bob.resolve_text_anchor(branch, &right).unwrap().is_none());
    bob.apply_update_v1(&alice.encode_update_v1(None).unwrap())
        .unwrap();
    assert_eq!(bob.resolve_text_anchor(branch, &left).unwrap(), Some(3));
    assert_eq!(bob.resolve_text_anchor(branch, &right).unwrap(), Some(3));
    bob.insert_text(branch, 3, "🎈").unwrap();
    assert_eq!(bob.resolve_text_anchor(branch, &start).unwrap(), Some(0));
    assert_eq!(bob.resolve_text_anchor(branch, &left).unwrap(), Some(3));
    assert_eq!(bob.resolve_text_anchor(branch, &right).unwrap(), Some(5));
    assert_eq!(bob.resolve_text_anchor(branch, &end).unwrap(), Some(6));
    assert_eq!(bob.resolve_text_anchor("other", &right).unwrap(), None);
    bob.delete_text(branch, 5, 1).unwrap();
    assert_eq!(bob.resolve_text_anchor(branch, &right).unwrap(), Some(5));

    let mut trailing = end;
    trailing.push(0);
    assert!(bob.resolve_text_anchor(branch, &trailing).is_err());
    assert!(bob.resolve_text_anchor(branch, &[0xff]).is_err());
}

#[test]
fn test_awareness_lifecycle() {
    let doc = CoreDocument::new(Some(1));
    let awareness1 = CoreAwareness::new(&doc);
    let awareness2 = CoreAwareness::new(&doc);

    awareness1
        .set_local_state(r#"{"user":"Alice","cursor":5}"#)
        .expect("set state");
    assert_eq!(
        awareness1.get_local_state(),
        Some(r#"{"user":"Alice","cursor":5}"#.to_string())
    );

    let u = awareness1.encode_update().expect("encode awareness");
    awareness2.apply_update(&u).expect("apply awareness update");

    assert_eq!(
        awareness2.state_for_client(awareness1.client_id()),
        Some(r#"{"user":"Alice","cursor":5}"#.to_string())
    );
}

#[test]
fn test_ffi_abi_and_error_handling() {
    assert_eq!(core_engine_abi_version(), 0x00010000);

    unsafe {
        // Null out_handle
        let err = core_engine_document_create(0, std::ptr::null_mut());
        assert_eq!(err, CoreEngineErrorCode::NullPointer);

        // Valid creation
        let mut handle: *mut CoreEngineDocumentHandle = std::ptr::null_mut();
        let err = core_engine_document_create(999, &mut handle);
        assert_eq!(err, CoreEngineErrorCode::Ok);
        assert!(!handle.is_null());

        let mut cid: u64 = 0;
        let err = core_engine_document_client_id(handle, &mut cid);
        assert_eq!(err, CoreEngineErrorCode::Ok);
        assert_eq!(cid, 999);

        // Text insert
        let chunk = CString::new("FFI Test Content").unwrap();
        let branch = CString::new("default").unwrap();
        let err = core_engine_document_insert_text(
            handle,
            branch.as_ptr(),
            0,
            chunk.as_ptr(),
            chunk.as_bytes().len(),
        );
        assert_eq!(err, CoreEngineErrorCode::Ok);

        // Text read
        let mut str_buf = CoreEngineStringBuffer::empty();
        let err = core_engine_document_get_text(handle, branch.as_ptr(), &mut str_buf);
        assert_eq!(err, CoreEngineErrorCode::Ok);
        assert!(!str_buf.data.is_null());
        assert_eq!(str_buf.length, 16);

        let slice = std::slice::from_raw_parts(str_buf.data as *const u8, str_buf.length);
        assert_eq!(std::str::from_utf8(slice).unwrap(), "FFI Test Content");

        core_engine_string_buffer_free(&mut str_buf);
        assert!(str_buf.data.is_null());

        // Destroy
        let err = core_engine_document_destroy(handle);
        assert_eq!(err, CoreEngineErrorCode::Ok);

        // Idempotent destroy with null
        let err = core_engine_document_destroy(std::ptr::null_mut());
        assert_eq!(err, CoreEngineErrorCode::Ok);
    }
}
