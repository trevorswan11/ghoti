package builtins

import (
	"html"
	"strings"
)

const fence = "```"

// HTML renders markdown blocks: a paragraph, a `- ` list, or a fenced code block each.
func HTML(blocks []string) string {
	var out strings.Builder
	for _, block := range blocks {
		switch {
		case strings.HasPrefix(block, fence):
			writeCode(&out, block)
		case strings.HasPrefix(block, "- "):
			out.WriteString("<ul>")
			for _, item := range strings.Split(block, "\n") {
				out.WriteString("<li>")
				writeInline(&out, strings.TrimPrefix(item, "- "))
				out.WriteString("</li>")
			}
			out.WriteString("</ul>")
		default:
			out.WriteString("<p>")
			writeInline(&out, block)
			out.WriteString("</p>")
		}
	}
	return out.String()
}

// writeCode renders a fenced block, whose first line names the language.
func writeCode(out *strings.Builder, block string) {
	language, body, _ := strings.Cut(strings.TrimPrefix(block, fence), "\n")
	body = strings.TrimSuffix(strings.TrimSuffix(body, fence), "\n")
	out.WriteString(`<pre><code class="language-` + html.EscapeString(language) + `">`)
	out.WriteString(html.EscapeString(body))
	out.WriteString("</code></pre>")
}

// writeInline renders code spans, bold, emphasis and links, escaping everything else.
func writeInline(out *strings.Builder, text string) {
	for len(text) > 0 {
		switch {
		case text[0] == '`':
			if end := strings.IndexByte(text[1:], '`'); end >= 0 {
				out.WriteString("<code>" + html.EscapeString(text[1:1+end]) + "</code>")
				text = text[end+2:]
				continue
			}
		case strings.HasPrefix(text, "**"):
			if end := strings.Index(text[2:], "**"); end >= 0 {
				out.WriteString("<strong>")
				writeInline(out, text[2:2+end])
				out.WriteString("</strong>")
				text = text[end+4:]
				continue
			}
		case text[0] == '*':
			if end := strings.IndexByte(text[1:], '*'); end >= 0 {
				out.WriteString("<em>")
				writeInline(out, text[1:1+end])
				out.WriteString("</em>")
				text = text[end+2:]
				continue
			}
		case text[0] == '[':
			if label, target, rest, ok := cutLink(text); ok {
				out.WriteString(`<a href="` + html.EscapeString(target) + `">`)
				writeInline(out, label)
				out.WriteString("</a>")
				text = rest
				continue
			}
		}

		// Plain text runs to the next character that could open a span
		next := strings.IndexAny(text[1:], "`*[")
		if next < 0 {
			next = len(text) - 1
		}
		out.WriteString(html.EscapeString(text[:next+1]))
		text = text[next+1:]
	}
}

// cutLink splits a leading `[label](target)` off text.
func cutLink(text string) (label, target, rest string, ok bool) {
	closing := strings.Index(text, "](")
	if closing < 0 || strings.ContainsAny(text[1:closing], "[\n") {
		return "", "", "", false
	}
	end := strings.IndexByte(text[closing:], ')')
	if end < 0 {
		return "", "", "", false
	}
	return text[1:closing], text[closing+2 : closing+end], text[closing+end+1:], true
}
