// Copyright 2026 Marcelo Cantos
// SPDX-License-Identifier: Apache-2.0

package sqlift

import (
	"crypto/sha256"
	"fmt"
	"sort"
	"strings"
)

// GeneratedType matches SQLite's table_xinfo hidden field values.
type GeneratedType int

const (
	GeneratedNormal  GeneratedType = 0
	GeneratedVirtual GeneratedType = 2
	GeneratedStored  GeneratedType = 3
)

// Column represents a single column in a table.
type Column struct {
	Name          string        `json:"name"`
	Type          string        `json:"type"` // Uppercase. Empty if untyped.
	NotNull       bool          `json:"notnull"`
	DefaultValue  string        `json:"default_value"`  // Raw SQL expression; empty if no default.
	PK            int           `json:"pk"`             // 0 = not PK, 1+ = position in composite PK.
	Collation     string        `json:"collation"`      // e.g. "NOCASE"; empty = default (BINARY).
	Generated     GeneratedType `json:"generated"`      // Normal, Virtual, or Stored.
	GeneratedExpr string        `json:"generated_expr"` // e.g. "first_name || ' ' || last_name"; empty if not generated.
	// Fill, set on a column of the desired schema, is an expression over the
	// table as it was that gives each row already there its value when a
	// migration adds the column. Empty: the rows take the DEFAULT. Excluded
	// from Equal and Hash. SQLite only.
	Fill string `json:"fill,omitempty"`
}

// Equal returns true if all column fields but Fill match.
func (c Column) Equal(o Column) bool {
	return c.Name == o.Name &&
		c.Type == o.Type &&
		c.NotNull == o.NotNull &&
		c.DefaultValue == o.DefaultValue &&
		c.PK == o.PK &&
		c.Collation == o.Collation &&
		c.Generated == o.Generated &&
		c.GeneratedExpr == o.GeneratedExpr
}

// CheckConstraint represents a CHECK constraint on a table.
type CheckConstraint struct {
	Name       string `json:"name"`       // empty if unnamed
	Expression string `json:"expression"` // e.g. "age > 0"
	// Column the CHECK is attached to; empty for a table-level constraint.
	Column string `json:"column,omitempty"`
}

// Equal returns true if name, expression and column match.
func (c CheckConstraint) Equal(o CheckConstraint) bool {
	return c.Name == o.Name && c.Expression == o.Expression && c.Column == o.Column
}

// ForeignKey represents a foreign key constraint.
type ForeignKey struct {
	ConstraintName string   `json:"constraint_name"` // empty if unnamed (cosmetic, excluded from Equal)
	FromColumns    []string `json:"from_columns"`
	ToTable        string   `json:"to_table"`
	ToColumns      []string `json:"to_columns"`
	OnUpdate       string   `json:"on_update"` // default "NO ACTION"
	OnDelete       string   `json:"on_delete"` // default "NO ACTION"
}

// Equal compares structural fields only, excluding ConstraintName (cosmetic).
func (f ForeignKey) Equal(o ForeignKey) bool {
	return sliceEqual(f.FromColumns, o.FromColumns) &&
		f.ToTable == o.ToTable &&
		sliceEqual(f.ToColumns, o.ToColumns) &&
		f.OnUpdate == o.OnUpdate &&
		f.OnDelete == o.OnDelete
}

// Table represents a database table.
type Table struct {
	Name             string            `json:"name"`
	Columns          []Column          `json:"columns"` // Ordered by cid.
	ForeignKeys      []ForeignKey      `json:"foreign_keys"`
	CheckConstraints []CheckConstraint `json:"check_constraints"`
	// UNIQUE constraints declared in the table body, each a column list,
	// sorted. An explicit CREATE UNIQUE INDEX is an [Index] instead.
	UniqueConstraints [][]string `json:"unique_constraints,omitempty"`
	PKConstraintName  string     `json:"pk_constraint_name"` // empty if unnamed (cosmetic, excluded from Equal)
	WithoutRowid      bool       `json:"without_rowid"`
	Strict            bool       `json:"strict"`
	RawSQL            string     `json:"raw_sql"` // Original CREATE TABLE from sqlite_master.
}

// Equal compares structural fields only, excluding RawSQL and PKConstraintName.
func (t Table) Equal(o Table) bool {
	if t.Name != o.Name || t.WithoutRowid != o.WithoutRowid || t.Strict != o.Strict {
		return false
	}
	if len(t.Columns) != len(o.Columns) {
		return false
	}
	for i := range t.Columns {
		if !t.Columns[i].Equal(o.Columns[i]) {
			return false
		}
	}
	if len(t.ForeignKeys) != len(o.ForeignKeys) {
		return false
	}
	for i := range t.ForeignKeys {
		if !t.ForeignKeys[i].Equal(o.ForeignKeys[i]) {
			return false
		}
	}
	if len(t.CheckConstraints) != len(o.CheckConstraints) {
		return false
	}
	for i := range t.CheckConstraints {
		if !t.CheckConstraints[i].Equal(o.CheckConstraints[i]) {
			return false
		}
	}
	if len(t.UniqueConstraints) != len(o.UniqueConstraints) {
		return false
	}
	for i := range t.UniqueConstraints {
		if !sliceEqual(t.UniqueConstraints[i], o.UniqueConstraints[i]) {
			return false
		}
	}
	return true
}

// Index represents a database index.
type Index struct {
	Name        string   `json:"name"`
	TableName   string   `json:"table_name"`
	Columns     []string `json:"columns"`
	Unique      bool     `json:"unique"`
	WhereClause string   `json:"where_clause"` // Partial index; empty if not partial.
	// Definition is the indexed column list as written, token-normalised.
	// It carries expressions, COLLATE and ASC/DESC, which Columns does not.
	// Empty when the producer did not record it.
	Definition string `json:"definition,omitempty"`
	RawSQL     string `json:"raw_sql"` // Original CREATE INDEX from sqlite_master.
}

// Equal compares structural fields only, excluding RawSQL.
func (idx Index) Equal(o Index) bool {
	return idx.Name == o.Name &&
		idx.TableName == o.TableName &&
		sliceEqual(idx.Columns, o.Columns) &&
		idx.Unique == o.Unique &&
		idx.WhereClause == o.WhereClause &&
		(idx.Definition == "" || o.Definition == "" || idx.Definition == o.Definition)
}

// View represents a database view.
type View struct {
	Name string `json:"name"`
	SQL  string `json:"sql"`
}

// Equal returns true if both name and SQL match.
func (v View) Equal(o View) bool {
	return v.Name == o.Name && v.SQL == o.SQL
}

// Trigger represents a database trigger.
type Trigger struct {
	Name      string `json:"name"`
	TableName string `json:"table_name"`
	SQL       string `json:"sql"`
}

// Equal returns true if all fields match.
func (tr Trigger) Equal(o Trigger) bool {
	return tr.Name == o.Name && tr.TableName == o.TableName && tr.SQL == o.SQL
}

// VirtualTable represents a CREATE VIRTUAL TABLE <name> USING <module>(<args>)
// declaration. Diff treats any change as drop+recreate (destructive); there is
// no in-place modification for virtual tables. RawSQL holds the original
// statement and is excluded from Equal so whitespace-only differences don't
// trigger spurious recreates.
type VirtualTable struct {
	Name   string `json:"name"`
	Module string `json:"module"`
	Args   string `json:"args"`
	RawSQL string `json:"raw_sql"`
}

// Equal compares structural fields only, excluding RawSQL.
func (vt VirtualTable) Equal(o VirtualTable) bool {
	return vt.Name == o.Name && vt.Module == o.Module && vt.Args == o.Args
}

// Schema represents the complete schema of a database.
type Schema struct {
	Tables        map[string]Table        `json:"tables"`
	Indexes       map[string]Index        `json:"indexes"`
	Views         map[string]View         `json:"views"`
	Triggers      map[string]Trigger      `json:"triggers"`
	VirtualTables map[string]VirtualTable `json:"virtual_tables,omitempty"`
}

// Equal returns true if all schema objects are structurally equal.
func (s Schema) Equal(o Schema) bool {
	if len(s.Tables) != len(o.Tables) {
		return false
	}
	for name, t := range s.Tables {
		ot, ok := o.Tables[name]
		if !ok || !t.Equal(ot) {
			return false
		}
	}
	if len(s.Indexes) != len(o.Indexes) {
		return false
	}
	for name, idx := range s.Indexes {
		oidx, ok := o.Indexes[name]
		if !ok || !idx.Equal(oidx) {
			return false
		}
	}
	if len(s.Views) != len(o.Views) {
		return false
	}
	for name, v := range s.Views {
		ov, ok := o.Views[name]
		if !ok || !v.Equal(ov) {
			return false
		}
	}
	if len(s.Triggers) != len(o.Triggers) {
		return false
	}
	for name, tr := range s.Triggers {
		otr, ok := o.Triggers[name]
		if !ok || !tr.Equal(otr) {
			return false
		}
	}
	if len(s.VirtualTables) != len(o.VirtualTables) {
		return false
	}
	for name, vt := range s.VirtualTables {
		ovt, ok := o.VirtualTables[name]
		if !ok || !vt.Equal(ovt) {
			return false
		}
	}
	return true
}

// hashPrefix names the version of the schema model a hash covers. It must
// match kHashPrefix in dist/sqlift.cpp.
const hashPrefix = "v2:"

// Hash returns a deterministic SHA-256 hex digest of the schema, prefixed
// with the schema-model version.
// The serialization format is identical to the C++ implementation
// for cross-language drift detection.
func (s Schema) Hash() string {
	var b strings.Builder

	// Tables in sorted order.
	for _, name := range sortedKeys(s.Tables) {
		table := s.Tables[name]
		b.WriteString("TABLE ")
		b.WriteString(name)
		b.WriteByte('\n')
		for _, col := range table.Columns {
			b.WriteString("  COL ")
			b.WriteString(col.Name)
			b.WriteByte(' ')
			b.WriteString(col.Type)
			if col.NotNull {
				b.WriteString(" NOTNULL")
			}
			b.WriteString(" DEFAULT=")
			b.WriteString(col.DefaultValue)
			b.WriteString(" PK=")
			fmt.Fprintf(&b, "%d", col.PK)
			if col.Collation != "" {
				b.WriteString(" COLLATE=")
				b.WriteString(col.Collation)
			}
			if col.Generated != GeneratedNormal {
				fmt.Fprintf(&b, " GENERATED=%d", int(col.Generated))
			}
			if col.GeneratedExpr != "" {
				b.WriteString(" EXPR=")
				b.WriteString(col.GeneratedExpr)
			}
			b.WriteByte('\n')
		}
		for _, fk := range table.ForeignKeys {
			b.WriteString("  FK")
			for _, c := range fk.FromColumns {
				b.WriteByte(' ')
				b.WriteString(c)
			}
			b.WriteString(" -> ")
			b.WriteString(fk.ToTable)
			b.WriteByte('(')
			for i, c := range fk.ToColumns {
				if i > 0 {
					b.WriteByte(',')
				}
				b.WriteString(c)
			}
			b.WriteString(") UPDATE=")
			b.WriteString(fk.OnUpdate)
			b.WriteString(" DELETE=")
			b.WriteString(fk.OnDelete)
			b.WriteByte('\n')
		}
		for _, chk := range table.CheckConstraints {
			b.WriteString("  CHECK")
			if chk.Name != "" {
				b.WriteString(" NAME=")
				b.WriteString(chk.Name)
			}
			if chk.Column != "" {
				b.WriteString(" COL=")
				b.WriteString(chk.Column)
			}
			b.WriteString(" EXPR=")
			b.WriteString(chk.Expression)
			b.WriteByte('\n')
		}
		for _, uq := range table.UniqueConstraints {
			b.WriteString("  UNIQUE")
			for _, c := range uq {
				b.WriteByte(' ')
				b.WriteString(c)
			}
			b.WriteByte('\n')
		}
		b.WriteString("  ROWID=")
		if table.WithoutRowid {
			b.WriteString("no")
		} else {
			b.WriteString("yes")
		}
		b.WriteByte('\n')
		if table.Strict {
			b.WriteString("  STRICT=yes\n")
		}
	}

	// Indexes in sorted order.
	for _, name := range sortedKeys(s.Indexes) {
		idx := s.Indexes[name]
		b.WriteString("INDEX ")
		b.WriteString(name)
		b.WriteString(" ON ")
		b.WriteString(idx.TableName)
		if idx.Unique {
			b.WriteString(" UNIQUE")
		}
		for _, c := range idx.Columns {
			b.WriteByte(' ')
			b.WriteString(c)
		}
		if idx.WhereClause != "" {
			b.WriteString(" WHERE ")
			b.WriteString(idx.WhereClause)
		}
		if idx.Definition != "" {
			b.WriteString(" DEF ")
			b.WriteString(idx.Definition)
		}
		b.WriteByte('\n')
	}

	// Views in sorted order.
	for _, name := range sortedKeys(s.Views) {
		view := s.Views[name]
		b.WriteString("VIEW ")
		b.WriteString(name)
		b.WriteByte(' ')
		b.WriteString(view.SQL)
		b.WriteByte('\n')
	}

	// Triggers in sorted order.
	for _, name := range sortedKeys(s.Triggers) {
		trig := s.Triggers[name]
		b.WriteString("TRIGGER ")
		b.WriteString(name)
		b.WriteByte(' ')
		b.WriteString(trig.SQL)
		b.WriteByte('\n')
	}

	// Virtual tables, conditional on non-empty so schemas without virtual
	// tables produce the same hash they did before this field existed.
	// Format MUST match dist/sqlift.cpp Schema::hash() byte-for-byte for
	// cross-language drift detection.
	if len(s.VirtualTables) > 0 {
		for _, name := range sortedKeys(s.VirtualTables) {
			vt := s.VirtualTables[name]
			b.WriteString("VTABLE ")
			b.WriteString(name)
			b.WriteString(" USING ")
			b.WriteString(vt.Module)
			b.WriteByte('(')
			b.WriteString(vt.Args)
			b.WriteString(")\n")
		}
	}

	sum := sha256.Sum256([]byte(b.String()))
	return fmt.Sprintf("%s%x", hashPrefix, sum)
}

// sortedKeys returns the keys of a map in sorted order.
func sortedKeys[V any](m map[string]V) []string {
	keys := make([]string, 0, len(m))
	for k := range m {
		keys = append(keys, k)
	}
	sort.Strings(keys)
	return keys
}

// sliceEqual returns true if two string slices are element-wise equal.
func sliceEqual(a, b []string) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if a[i] != b[i] {
			return false
		}
	}
	return true
}
