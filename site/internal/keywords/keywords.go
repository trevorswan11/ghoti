// Package keywords holds the table of reserved words that the compiler and this site share.
package keywords

import (
	"bytes"
	_ "embed"
	"encoding/json"
)

//go:embed keywords.json
var source []byte

// Keyword is one reserved word, integer type family or worded operator.
type Keyword struct {
	Name string   `json:"name"`
	Doc  []string `json:"doc"`
	// Keyword is false for an entry the lexer has no keyword for, like `iN` or `?`
	Keyword *bool `json:"keyword"`
	// ID names the compiler's constant when it isn't the spelling in capitals
	ID string `json:"id"`
	// Token names the compiler's token type when it isn't the constant's name
	Token string `json:"token"`
}

// IsKeyword reports whether the lexer reserves the name.
func (k Keyword) IsKeyword() bool { return k.Keyword == nil || *k.Keyword }

// Section groups related keywords under a heading.
type Section struct {
	Title    string    `json:"title"`
	Keywords []Keyword `json:"keywords"`
}

// Table is the whole file. Each Intro and Doc is a list of markdown blocks.
type Table struct {
	Intro    []string  `json:"intro"`
	Sections []Section `json:"sections"`
}

// All is the table, parsed once at startup.
var All = mustParse(source)

func mustParse(data []byte) Table {
	var table Table
	decoder := json.NewDecoder(bytes.NewReader(data))
	decoder.DisallowUnknownFields()
	if err := decoder.Decode(&table); err != nil {
		panic("keywords.json: " + err.Error())
	}
	return table
}
