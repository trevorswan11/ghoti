// Package attributes holds the table of `@[...]` attributes that the compiler and this site share.
package attributes

import (
	"bytes"
	_ "embed"
	"encoding/json"
)

//go:embed attributes.json
var source []byte

// Attribute is one name an `@[...]` list takes.
type Attribute struct {
	Name string `json:"name"`
	// Signature is the name with what it takes, as an editor shows it
	Signature string `json:"signature"`
	MinArgs   int    `json:"min_args"`
	MaxArgs   int    `json:"max_args"`
	// Targets are what it may be written on: decl, fn_decl, fn, field, import, impl or param
	Targets []string `json:"targets"`
	// Repeatable is true when one list may name it more than once
	Repeatable bool     `json:"repeatable"`
	Doc        []string `json:"doc"`
}

// Table is the whole file. Each Intro and Doc is a list of markdown blocks.
type Table struct {
	Intro      []string    `json:"intro"`
	Attributes []Attribute `json:"attributes"`
}

// All is the table, parsed once at startup.
var All = mustParse(source)

func mustParse(data []byte) Table {
	var table Table
	decoder := json.NewDecoder(bytes.NewReader(data))
	decoder.DisallowUnknownFields()
	if err := decoder.Decode(&table); err != nil {
		panic("attributes.json: " + err.Error())
	}
	return table
}
