package attributes

import (
	"strings"
	"testing"

	"webserver/internal/builtins"
)

var targets = map[string]bool{"decl": true, "fn_decl": true, "fn": true, "field": true, "import": true, "impl": true, "param": true}

func TestTableIsWellFormed(t *testing.T) {
	seen := map[string]bool{}
	for _, attribute := range All.Attributes {
		if seen[attribute.Name] {
			t.Errorf("%s is listed twice", attribute.Name)
		}
		seen[attribute.Name] = true
		if !strings.HasPrefix(attribute.Signature, attribute.Name) {
			t.Errorf("%s: the signature %q must start with the name", attribute.Name, attribute.Signature)
		}
		if attribute.MinArgs < 0 || attribute.MaxArgs < attribute.MinArgs || attribute.MaxArgs > 255 {
			t.Errorf("%s takes %d to %d arguments", attribute.Name, attribute.MinArgs, attribute.MaxArgs)
		}
		if len(attribute.Targets) == 0 {
			t.Errorf("%s goes on nothing", attribute.Name)
		}
		for _, target := range attribute.Targets {
			if !targets[target] {
				t.Errorf("%s: unknown target %q", attribute.Name, target)
			}
		}
		if len(attribute.Doc) == 0 {
			t.Errorf("%s has no doc", attribute.Name)
		}
	}
}

func TestEveryDocRenders(t *testing.T) {
	for _, attribute := range All.Attributes {
		rendered := builtins.HTML(attribute.Doc)
		if strings.Contains(rendered, "`") || strings.Contains(rendered, "**") {
			t.Errorf("%s: markup left unrendered in %s", attribute.Name, rendered)
		}
	}
}
