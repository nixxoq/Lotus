use crate::error::ServerError;
use unicode_casefold::UnicodeCaseFold;
use unicode_normalization::UnicodeNormalization;

/// Portable comparison key. Original spelling stays in the catalog and Markdown filename.
pub(crate) fn path_key(path: &str) -> Result<String, ServerError> {
    if path.is_empty()
        || path.len() > 1024
        || path
            .chars()
            .any(|c| c.is_control() || matches!(c, '\\' | ':' | '<' | '>' | '"' | '|' | '?' | '*'))
    {
        return Err(ServerError::BadRequest("Invalid document path".into()));
    }
    let components: Vec<_> = path.split('/').collect();
    if components
        .iter()
        .any(|part| part.is_empty() || *part == "." || *part == ".." || part.ends_with([' ', '.']))
    {
        return Err(ServerError::BadRequest(
            "Document path must be a safe relative path".into(),
        ));
    }
    let key: String = path.nfd().case_fold().nfc().collect();
    let root = key.split('/').next().unwrap_or_default();
    if matches!(root, ".kb" | ".obsidian") {
        return Err(ServerError::BadRequest(
            "Document path overlaps vault metadata".into(),
        ));
    }
    for part in key.split('/') {
        let stem = part.split('.').next().unwrap_or_default();
        if matches!(stem, "con" | "prn" | "aux" | "nul")
            || (stem.len() == 4
                && (stem.starts_with("com") || stem.starts_with("lpt"))
                && matches!(stem.as_bytes()[3], b'1'..=b'9'))
        {
            return Err(ServerError::BadRequest(
                "Document path contains a reserved filename".into(),
            ));
        }
    }
    Ok(key)
}
