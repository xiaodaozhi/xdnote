use crate::{markdown_options, reference_expansion_complete, RenderError, MAX_SOURCE_BYTES};
use pulldown_cmark::{Event, Options, Parser, Tag};
use std::ops::Range;

struct Edit<'a> {
    range: Range<usize>,
    replacement: &'a str,
}

fn marker_spacing(source: &str, range: Range<usize>, heading: bool) -> Option<Edit<'static>> {
    let text = &source[range.clone()];
    let text = text.trim_end_matches(['\r', '\n']);
    let marker_len = if heading {
        text.bytes().take_while(|&byte| byte == b'#').count()
    } else if text.starts_with(['-', '+', '*']) {
        1
    } else {
        let digits = text.bytes().take_while(u8::is_ascii_digit).count();
        (digits > 0 && matches!(text.as_bytes().get(digits), Some(b'.' | b')')))
            .then_some(digits + 1)?
    };
    if marker_len == 0 || text.contains(['\r', '\n']) {
        return None;
    }
    let after_marker = &text[marker_len..];
    let content = if heading {
        after_marker.trim_start_matches([' ', '\t'])
    } else {
        after_marker.trim_start_matches(' ')
    };
    let spaces = after_marker.len() - content.len();
    // Five spaces after a list delimiter can introduce an indented code block.
    if content.is_empty()
        || spaces == 0
        || (after_marker.starts_with(' ') && spaces == 1)
        || (!heading && (spaces > 4 || content.starts_with('\t')))
    {
        return None;
    }
    let start = range.start + marker_len;
    Some(Edit {
        range: start..start + spaces,
        replacement: " ",
    })
}

fn first_line_ending(text: &str) -> Option<(usize, &str)> {
    let start = text.find(['\r', '\n'])?;
    let rest = &text[start..];
    Some((
        start,
        if rest.starts_with("\r\n") {
            &rest[..2]
        } else {
            &rest[..1]
        },
    ))
}

fn block_spacing(
    source: &str,
    left: usize,
    right: usize,
    beside_heading: bool,
) -> Option<Edit<'_>> {
    let gap = source.get(left..right)?;
    if !gap
        .bytes()
        .all(|byte| matches!(byte, b' ' | b'\t' | b'\r' | b'\n'))
    {
        return None;
    }
    let preceding = &source[..left];
    let (start, line_ending) = if preceding.ends_with("\r\n") {
        (left, "\r\n")
    } else if preceding.ends_with('\n') {
        (left, "\n")
    } else if preceding.ends_with('\r') && !gap.starts_with('\n') {
        (left, "\r")
    } else {
        let (offset, ending) = first_line_ending(gap)?;
        let start = left + offset + ending.len();
        let ending = if offset == 0 && preceding.ends_with('\r') {
            "\r\n"
        } else {
            ending
        };
        (start, ending)
    };
    // Keep any indentation before the next block and the preceding line ending.
    let blank_lines = &source[start..right];
    let end = blank_lines
        .rfind(['\r', '\n'])
        .map_or(start, |last| start + last + 1);
    let replacement = first_line_ending(&source[start..end]).map_or(line_ending, |(_, eol)| eol);
    ((start != end || beside_heading) && &source[start..end] != replacement).then_some(Edit {
        range: start..end,
        replacement,
    })
}

fn bounded_parser(source: &str, options: Options) -> Result<Parser<'_>, RenderError> {
    let parser = Parser::new_ext(source, options);
    let largest = parser
        .reference_definitions()
        .iter()
        .map(|(_, definition)| {
            definition.dest.len() + definition.title.as_ref().map_or(0, |title| title.len())
        })
        .max()
        .unwrap_or(0);
    if reference_expansion_complete(source, largest) {
        Ok(parser)
    } else {
        Err(RenderError::OutputLimit)
    }
}

pub(crate) fn optimize(source: &str, positions: &mut [usize]) -> Result<Vec<u8>, RenderError> {
    let options = markdown_options();
    // Recognize front matter as opaque while choosing edits. Check semantics
    // with the same parser options as the actual xdnote preview.
    let planning = options
        | Options::ENABLE_YAML_STYLE_METADATA_BLOCKS
        | Options::ENABLE_PLUSES_DELIMITED_METADATA_BLOCKS;
    let mut edits = Vec::new();
    let (mut depth, mut root_list, mut previous) = (0, false, None);
    for (event, range) in bounded_parser(source, planning)?.into_offset_iter() {
        match event {
            Event::Start(tag) => {
                if depth == 0 {
                    root_list = matches!(tag, Tag::List(_));
                    let heading = matches!(tag, Tag::Heading { .. });
                    if heading || matches!(tag, Tag::Paragraph) {
                        if let Some((end, was_heading)) = previous {
                            edits.extend(block_spacing(
                                source,
                                end,
                                range.start,
                                heading || was_heading,
                            ));
                        }
                        previous = Some((range.end, heading));
                    } else {
                        previous = None;
                    }
                    if heading {
                        edits.extend(marker_spacing(source, range, true));
                    }
                } else if depth == 1 && root_list && matches!(tag, Tag::Item) {
                    edits.extend(marker_spacing(source, range, false));
                }
                depth += 1;
            }
            Event::End(_) => depth -= 1,
            _ if depth == 0 => previous = None,
            _ => {}
        }
    }
    if edits.is_empty() {
        return Ok(source.as_bytes().to_vec());
    }

    let mut result = String::with_capacity(source.len());
    let mut position = 0;
    for edit in &edits {
        result.push_str(&source[position..edit.range.start]);
        result.push_str(edit.replacement);
        position = edit.range.end;
    }
    result.push_str(&source[position..]);
    if result.len() > MAX_SOURCE_BYTES {
        return Err(RenderError::OutputLimit);
    }

    let before = bounded_parser(source, options)?;
    let after = bounded_parser(&result, options)?;
    let definitions = before.reference_definitions();
    let new_definitions = after.reference_definitions();
    let references_match = definitions.iter().count() == new_definitions.iter().count()
        && definitions.iter().all(|(id, definition)| {
            new_definitions.get(id).is_some_and(|updated| {
                definition.dest == updated.dest && definition.title == updated.title
            })
        });
    if !references_match || !before.eq(after) {
        return Ok(source.as_bytes().to_vec());
    }

    for position in positions {
        let original = *position;
        let mut delta = 0isize;
        for edit in edits.iter().take_while(|edit| edit.range.start <= original) {
            if original < edit.range.end {
                let offset = if original == edit.range.start {
                    0
                } else {
                    edit.replacement.len()
                };
                *position = (edit.range.start + offset).saturating_add_signed(delta);
                break;
            }
            delta += edit.replacement.len() as isize - edit.range.len() as isize;
            *position = original.saturating_add_signed(delta);
        }
    }
    Ok(result.into_bytes())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn normalizes_markers_and_blank_lines_and_maps_utf8_positions() {
        let original = "##\t  中文😀\r\n首段  \r\n续行\r\n \r\n\r\n后一段\r\n\r\n+   [x] 项目\r\n+  下一项\r\n\r\n3)   编号";
        let expected = "## 中文😀\r\n\r\n首段  \r\n续行\r\n\r\n后一段\r\n\r\n+ [x] 项目\r\n+ 下一项\r\n\r\n3) 编号";
        let mut positions = [original.find('😀').unwrap(), original.find('编').unwrap()];
        assert_eq!(
            optimize(original, &mut positions).unwrap(),
            expected.as_bytes()
        );
        assert_eq!(
            positions,
            [expected.find('😀').unwrap(), expected.find('编').unwrap()]
        );
        assert_eq!(
            optimize(expected, &mut positions).unwrap(),
            expected.as_bytes()
        );
    }

    #[test]
    fn preserves_front_matter_code_tables_references_and_nested_blocks() {
        let protected = concat!(
            "---\n#  metadata comment\nlist:\n-  item\n---\n\n",
            "```markdown\n#  literal  \n-   code\n\n\n```\n\n",
            "    #  indented  \n\n",
            "| p  | q |\n|:---|--:|\n| a\\|b | `c` |\n\n",
            "> #  quoted\n> +   nested\n\n",
            "-    outer\n     -   nested\n\n",
            "[unused]: elsewhere.md \"title\"\n\n",
            "![🌄][pic]\n\n[pic]: assets/images/a.png\n\n",
            "<script>\n#  literal\n</script>\n\n",
        );
        let original = format!("{protected}#   标题\n正文\\\n换行");
        let expected = format!("{protected}# 标题\n\n正文\\\n换行");
        assert_eq!(optimize(&original, &mut []).unwrap(), expected.as_bytes());
    }

    #[test]
    fn keeps_lone_cr_and_does_not_resolve_ambiguous_syntax() {
        let original = "#中文\r\r#   标题\r正文\r\r-     indented code\r\r```\r#  unmatched fence";
        let expected = "#中文\r\r# 标题\r\r正文\r\r-     indented code\r\r```\r#  unmatched fence";
        assert_eq!(optimize(original, &mut []).unwrap(), expected.as_bytes());
    }
}
