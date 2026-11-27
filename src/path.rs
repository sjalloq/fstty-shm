//! Hierarchical path syntax.
//!
//! - Components are separated by `.`.
//! - A `.` inside `[...]` does not separate, so `gen[1.5]` is one component.
//! - A component starting with `\` is an escaped identifier: it runs to the
//!   next whitespace (or the end of the path) and may contain any other
//!   character, including `.` and brackets. The `\` and the terminating
//!   whitespace are not part of the name: `tb.\a.b .c` is `tb`, `a.b`, `c`.
//! - Plain components may not contain whitespace, `\` or `"`.

/// Splits `text` into exact hierarchy components. An empty string is the
/// root (no components).
pub fn parse(text: &str) -> Result<Vec<String>, String> {
    let mut components = Vec::new();
    let mut rest = text;
    while !rest.is_empty() {
        let (component, after) = if let Some(escaped) = rest.strip_prefix('\\') {
            let end = escaped.find(char::is_whitespace).unwrap_or(escaped.len());
            if end == 0 {
                return Err("empty escaped identifier".into());
            }
            (&escaped[..end], escaped[end..].trim_start())
        } else {
            let mut depth = 0usize;
            let mut end = rest.len();
            for (i, c) in rest.char_indices() {
                match c {
                    '[' => depth += 1,
                    ']' => depth = depth.saturating_sub(1),
                    '.' if depth == 0 => {
                        end = i;
                        break;
                    }
                    // REVISIT: why is `"` rejected? There is no quoting syntax
                    // and no recorded reason.
                    c if c.is_whitespace() || c == '\\' || c == '"' => {
                        return Err(format!(
                            "unexpected {c:?} in a plain component; escape it as \\name"
                        ));
                    }
                    _ => {}
                }
            }
            (&rest[..end], &rest[end..])
        };
        if component.is_empty() {
            return Err("empty path component".into());
        }
        components.push(component.to_owned());
        rest = match after.strip_prefix('.') {
            Some("") => return Err("path ends with '.'".into()),
            Some(next) => next,
            None if after.is_empty() => after,
            None => return Err(format!("expected '.' before {after:?}")),
        };
    }
    Ok(components)
}

/// Is `name` a plain component, which [`parse`] reads back as itself?
fn is_plain(name: &str) -> bool {
    let mut depth = 0usize;
    !name.is_empty()
        && name.chars().all(|c| match c {
            '[' => {
                depth += 1;
                true
            }
            ']' => {
                depth = depth.saturating_sub(1);
                true
            }
            '.' => depth > 0,
            c => !(c.is_whitespace() || c == '\\' || c == '"'),
        })
}

/// Appends component `name` to `out` so that [`parse`] reads it back as
/// `name`: as is when it is a plain component, otherwise as an escaped
/// identifier (`\name` followed by a space). A name containing whitespace
/// is still written, but [`parse`] will not read it back as `name`.
// REVISIT: should a name containing whitespace be an error? As written,
// `join` produces a path that `parse` rejects.
fn push_quoted(out: &mut String, name: &str) {
    if is_plain(name) {
        out.push_str(name);
    } else {
        out.push('\\');
        out.push_str(name);
        out.push(' ');
    }
}

/// Appends component `name` to `parent` (empty for the root).
pub fn join(parent: &str, name: &str) -> String {
    let mut out = parent.to_owned();
    if !out.is_empty() {
        out.push('.');
    }
    push_quoted(&mut out, name);
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn plain_and_brackets() {
        assert_eq!(
            parse("tb.dut.gen[0].q").unwrap(),
            ["tb", "dut", "gen[0]", "q"]
        );
        assert_eq!(parse("a.b[1.5]").unwrap(), ["a", "b[1.5]"]);
        assert!(parse("").unwrap().is_empty());
    }

    #[test]
    fn escaped() {
        assert_eq!(parse("tb.\\a.b .c").unwrap(), ["tb", "a.b", "c"]);
        assert_eq!(parse("tb.\\a.b").unwrap(), ["tb", "a.b"]);
    }

    #[test]
    fn join_round_trips() {
        let names = ["tb", "gen[0]", "gen_bit[0].hand_mux", "a.b", "x[1.5]", "q"];
        let mut path = String::new();
        for name in names {
            path = join(&path, name);
        }
        assert_eq!(parse(&path).unwrap(), names);
        assert_eq!(join("tb", "u"), "tb.u");
        assert_eq!(join("tb", "a.b"), "tb.\\a.b ");
        // join("", name) agrees with what parse reads back as a single component.
        for name in names
            .iter()
            .chain(&["a]b.c", "[.]x", "\\x", "a\"b", "a b", "]."])
        {
            let single = matches!(parse(name), Ok(p) if p.len() == 1 && p[0] == *name);
            assert_eq!(join("", name) == *name, single, "{name}");
        }
    }

    #[test]
    fn errors() {
        for bad in ["tb..x", "tb.", ".tb", "tb.a b", "tb.\\ x", "tb.\\a.b x"] {
            assert!(parse(bad).is_err(), "{bad}");
        }
    }
}
