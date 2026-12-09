// Package builtins holds the table of `@builtin` functions that the compiler and this site share.
package builtins

import (
	"bytes"
	_ "embed"
	"encoding/json"
)

//go:embed builtins.json
var source []byte

// Builtin is one `@builtin` or special form.
type Builtin struct {
	Name      string   `json:"name"`
	Signature string   `json:"signature"`
	Doc       []string `json:"doc"`
	// Special marks a form the parser handles itself
	Special bool `json:"special"`
}

// Section groups related builtins under a heading.
type Section struct {
	Title    string    `json:"title"`
	Intro    []string  `json:"intro"`
	Builtins []Builtin `json:"builtins"`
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
		panic("builtins.json: " + err.Error())
	}
	return table
}
