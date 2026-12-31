#pragma once

#include <array>
#include <string>
#include <string_view>

#include <stdx/option.hh>

namespace ghoti::mod { struct module_t; } // namespace ghoti::mod

namespace ghoti::sema {

// Where std gives a public `builtin` declaration to users
struct std_name {
    std::string_view builtin;
    std::string_view std_path;
};

// Every public `builtin` declaration's std path, which a test keeps complete
inline constexpr std::array STD_REEXPORTED_TYPE_NAMES{
    std_name{"Option", "std.Option"},
    std_name{"Result", "std.Result"},
    std_name{"SourceLocation", "std.SourceLocation"},
    std_name{"Drop", "std.Drop"},
    std_name{"NeedsDrop", "std.NeedsDrop"},
    std_name{"MustRelease", "std.MustRelease"},
    std_name{"drop", "std.drop"},
    std_name{"ErasedFrom", "std.ErasedFrom"},
    std_name{"Coerces", "std.Coerces"},
    std_name{"From", "std.From"},
    std_name{"Into", "std.Into"},
    std_name{"TryFrom", "std.TryFrom"},
    std_name{"TryInto", "std.TryInto"},
    std_name{"OutOfRange", "std.OutOfRange"},
    std_name{"NoSuchVariant", "std.NoSuchVariant"},
    std_name{"WrongLength", "std.WrongLength"},
    std_name{"Order", "std.cmp.Order"},
    std_name{"PartialEquatable", "std.cmp.PartialEquatable"},
    std_name{"Equatable", "std.cmp.Equatable"},
    std_name{"PartialComparable", "std.cmp.PartialComparable"},
    std_name{"Comparable", "std.cmp.Comparable"},
    std_name{"Flow", "std.ops.Flow"},
    std_name{"Unwrappable", "std.ops.Unwrappable"},
    std_name{"Rewrappable", "std.ops.Rewrappable"},
    std_name{"Wrappable", "std.ops.Wrappable"},
    std_name{"Indexable", "std.ops.Indexable"},
    std_name{"Add", "std.ops.Add"},
    std_name{"Sub", "std.ops.Sub"},
    std_name{"Mul", "std.ops.Mul"},
    std_name{"Div", "std.ops.Div"},
    std_name{"Rem", "std.ops.Rem"},
    std_name{"BitAnd", "std.ops.BitAnd"},
    std_name{"BitOr", "std.ops.BitOr"},
    std_name{"BitXor", "std.ops.BitXor"},
    std_name{"Shl", "std.ops.Shl"},
    std_name{"Shr", "std.ops.Shr"},
    std_name{"AddAssign", "std.ops.AddAssign"},
    std_name{"SubAssign", "std.ops.SubAssign"},
    std_name{"MulAssign", "std.ops.MulAssign"},
    std_name{"DivAssign", "std.ops.DivAssign"},
    std_name{"RemAssign", "std.ops.RemAssign"},
    std_name{"BitAndAssign", "std.ops.BitAndAssign"},
    std_name{"BitOrAssign", "std.ops.BitOrAssign"},
    std_name{"BitXorAssign", "std.ops.BitXorAssign"},
    std_name{"ShlAssign", "std.ops.ShlAssign"},
    std_name{"ShrAssign", "std.ops.ShrAssign"},
    std_name{"Neg", "std.ops.Neg"},
    std_name{"BitNot", "std.ops.BitNot"},
    std_name{"TypeInfo", "std.meta.TypeInfo"},
    std_name{"IntInfo", "std.meta.IntInfo"},
    std_name{"FloatInfo", "std.meta.FloatInfo"},
    std_name{"PointerInfo", "std.meta.PointerInfo"},
    std_name{"SliceInfo", "std.meta.SliceInfo"},
    std_name{"ArrayInfo", "std.meta.ArrayInfo"},
    std_name{"VectorInfo", "std.meta.VectorInfo"},
    std_name{"StructInfo", "std.meta.StructInfo"},
    std_name{"StructFieldInfo", "std.meta.StructFieldInfo"},
    std_name{"ExcludedRange", "std.meta.ExcludedRange"},
    std_name{"UnionInfo", "std.meta.UnionInfo"},
    std_name{"UnionFieldInfo", "std.meta.UnionFieldInfo"},
    std_name{"EnumInfo", "std.meta.EnumInfo"},
    std_name{"EnumFieldInfo", "std.meta.EnumFieldInfo"},
    std_name{"FnInfo", "std.meta.FnInfo"},
    std_name{"Signedness", "std.meta.Signedness"},
    std_name{"CallConv", "std.meta.CallConv"},
    std_name{"CallModifier", "std.meta.CallModifier"},
    std_name{"Inline", "std.meta.Inline"},
    std_name{"BranchHint", "std.meta.BranchHint"},
    std_name{"Visibility", "std.meta.Visibility"},
    std_name{"StructLayout", "std.meta.StructLayout"},
    std_name{"Linkage", "std.meta.Linkage"},
    std_name{"ExportOptions", "std.meta.ExportOptions"},
    std_name{"CompileError", "std.meta.CompileError"},
    std_name{"Skip", "std.cmp.Skip"},
    std_name{"has_marker", "std.meta.has_marker"},
    std_name{"anonymous_with", "std.meta.anonymous_with"},
    std_name{"callable", "std.meta.callable"},
    std_name{"return_type", "std.meta.return_type"},
    std_name{"require_tagged", "std.meta.require_tagged"},
    std_name{"tag_index", "std.meta.tag_index"},
    std_name{"Os", "std.target.Os"},
    std_name{"Arch", "std.target.Arch"},
    std_name{"Abi", "std.target.Abi"},
    std_name{"Family", "std.target.Family"},
    std_name{"Endian", "std.target.Endian"},
    std_name{"OptimizeMode", "std.target.OptimizeMode"},
    std_name{"Cpu", "std.cpu.Cpu"},
    std_name{"CpuFeature", "std.cpu.CpuFeature"},
    std_name{"CpuFeatureSet", "std.cpu.CpuFeatureSet"},
    std_name{"cpu", "std.cpu.target"},
    std_name{"MemoryOrder", "std.atomic.MemoryOrder"},
    std_name{"AtomicRmwOp", "std.atomic.AtomicRmwOp"},
    std_name{"ReduceOp", "std.simd.ReduceOp"},
    std_name{"Test", "std.testing.Test"},
    std_name{"ExitCode", "std.process.ExitCode"},
    std_name{"Send", "std.Send"},
    std_name{"Sync", "std.Sync"},
    std_name{"Owned", "std.Owned"},
    std_name{"Copy", "std.Copy"},
    std_name{"Iterator", "std.Iterator"},
    std_name{"Generator", "std.Generator"},
    std_name{"Future", "std.async.Future"},
    std_name{"Poll", "std.async.Poll"},
    std_name{"Context", "std.async.Context"},
    std_name{"Waker", "std.async.Waker"},
    std_name{"AsyncFrame", "std.async.AsyncFrame"},
    std_name{"retire", "std.async.retire"},
    std_name{"retire_in_place", "std.async.retire_in_place"},
    std_name{"Stream", "std.async.Stream"},
    std_name{"AsyncGenerator", "std.async.AsyncGenerator"},
    std_name{"Item", "std.async.Item"},
    std_name{"Next", "std.async.Next"},
    std_name{"next", "std.async.next"},
    std_name{"CancelStream", "std.async.CancelStream"},
    std_name{"cancel_stream", "std.async.cancel_stream"},
    std_name{"mem_replace", "std.mem.replace"},
    std_name{"mem_swap", "std.mem.swap"},
    std_name{"mem_read", "std.mem.read"},
    std_name{"mem_forget", "std.mem.forget_unchecked"},
    std_name{"mem_drop_in_place", "std.mem.drop_in_place"},
    std_name{"ValueTable", "std.mem.ValueTable"},
    std_name{"value_table", "std.mem.value_table"},
};

// The std path of the `builtin` declaration `name`, if it has one
[[nodiscard]] auto std_path_of(std::string_view name) noexcept -> stdx::option<std::string_view>;

// Whether `module` imports the library module `name` at its top level, as `import std;`
[[nodiscard]] auto imports_library(const mod::module_t& module, std::string_view name) -> bool;

// How a diagnostic in `module` names `builtin.<name>`: its std path when the module imports std
[[nodiscard]] auto builtin_display_name(const mod::module_t& module, std::string_view name)
    -> std::string;

} // namespace ghoti::sema
