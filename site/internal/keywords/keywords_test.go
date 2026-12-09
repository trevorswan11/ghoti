package keywords

import (
	"strings"
	"testing"

	"webserver/internal/builtins"
)

func TestTableIsWellFormed(t *testing.T) {
	seen := map[string]bool{}
	for _, section := range All.Sections {
		if section.Title == "" || len(section.Keywords) == 0 {
			t.Errorf("section %q needs a title and at least one keyword", section.Title)
		}
		for _, keyword := range section.Keywords {
			if seen[keyword.Name] {
				t.Errorf("%s is listed twice", keyword.Name)
			}
			seen[keyword.Name] = true
			if len(keyword.Doc) == 0 {
				t.Errorf("%s has no doc", keyword.Name)
			}
		}
	}
}

func TestEveryDocRenders(t *testing.T) {
	for _, section := range All.Sections {
		for _, keyword := range section.Keywords {
			rendered := builtins.HTML(keyword.Doc)
			if strings.Contains(rendered, "`") || strings.Contains(rendered, "**") {
				t.Errorf("%s: markup left unrendered in %s", keyword.Name, rendered)
			}
		}
	}
}
