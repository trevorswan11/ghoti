package builtins

import (
	"strings"
	"testing"
)

func TestTableIsWellFormed(t *testing.T) {
	seen := map[string]bool{}
	for _, section := range All.Sections {
		if section.Title == "" || len(section.Builtins) == 0 {
			t.Errorf("section %q needs a title and at least one builtin", section.Title)
		}
		for _, builtin := range section.Builtins {
			if seen[builtin.Name] {
				t.Errorf("%s is listed twice", builtin.Name)
			}
			seen[builtin.Name] = true
			if !strings.HasPrefix(builtin.Signature, builtin.Name) {
				t.Errorf("%s: the signature must start with the name", builtin.Name)
			}
			if len(builtin.Doc) == 0 {
				t.Errorf("%s has no doc", builtin.Name)
			}
		}
	}
}

func TestHTML(t *testing.T) {
	cases := []struct{ name, block, want string }{
		{"paragraph", "a < b", "<p>a &lt; b</p>"},
		{"code span", "use `&mut T` here", "<p>use <code>&amp;mut T</code> here</p>"},
		{"bold and emphasis", "**never** *previous*", "<p><strong>never</strong> <em>previous</em></p>"},
		{"link", "a [peer type](/doc/syntax/types).", `<p>a <a href="/doc/syntax/types">peer type</a>.</p>`},
		{"brackets in code", "`[4]f32` and `*ptr`", "<p><code>[4]f32</code> and <code>*ptr</code></p>"},
		{"list", "- `a` → 1\n- b", "<ul><li><code>a</code> → 1</li><li>b</li></ul>"},
		{"code block", "```ghoti\nconst a = 1 < 2;\n```", `<pre><code class="language-ghoti">const a = 1 &lt; 2;</code></pre>`},
	}
	for _, c := range cases {
		if got := HTML([]string{c.block}); got != c.want {
			t.Errorf("%s:\n got %s\nwant %s", c.name, got, c.want)
		}
	}
}

func TestEveryDocRenders(t *testing.T) {
	for _, section := range All.Sections {
		for _, builtin := range section.Builtins {
			rendered := HTML(builtin.Doc)
			if strings.Contains(rendered, "`") || strings.Contains(rendered, "**") {
				t.Errorf("%s: markup left unrendered in %s", builtin.Name, rendered)
			}
		}
	}
}
