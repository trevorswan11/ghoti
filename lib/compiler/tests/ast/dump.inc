R"(ExpressionStatement
└─ Expr: ArrayExpression
    ├─ Size: (inferred)
    ├─ Null terminated: true
    ├─ Type: ExplicitType (modifier: PTR)
    │   └─ IdentifierExpression: N
    └─ Items:
        ├─ IdentifierExpression: a
        ├─ IdentifierExpression: b
        ├─ IdentifierExpression: c
        ├─ IdentifierExpression: d
        ├─ IdentifierExpression: e
        ├─ IntLiteralExpression: 3
        └─ StringExpression: 54
ExpressionStatement
└─ Expr: BinaryExpression (BOOLEAN_OR)
    ├─ LHS: BinaryExpression (LT_EQ)
    │   ├─ LHS: IdentifierExpression: a
    │   └─ RHS: IdentifierExpression: b
    └─ RHS: BinaryExpression (BOOLEAN_AND)
        ├─ LHS: BinaryExpression (EQ)
        │   ├─ LHS: IdentifierExpression: c
        │   └─ RHS: IdentifierExpression: d
        └─ RHS: IdentifierExpression: e
ExpressionStatement
└─ Expr: BinaryExpression (BOOLEAN_OR)
    ├─ LHS: IdentifierExpression: a
    └─ RHS: BinaryExpression (EQ)
        ├─ LHS: IndexExpression
        │   ├─ Object: IdentifierExpression: b
        │   └─ Index: IntLiteralExpression: 3uz
        └─ RHS: UnaryExpression (BANG)
            └─ Operand: IdentifierExpression: c
ContinueStatement
ReturnStatement
└─ Value: EnumExpression
    ├─ Enumerations:
    │   └─ Name: IdentifierExpression: RED
    └─ Non-Exhaustive: false
ImportStatement
├─ Public: false
└─ Library: IdentifierExpression: std
ImportStatement
├─ Public: true
├─ File: StringExpression: ast/node.p
└─ Alias: IdentifierExpression: node
DiscardStatement
└─ Discarded: EnumExpression
    ├─ Enumerations:
    │   └─ Name: IdentifierExpression: RED
    └─ Non-Exhaustive: true
DeclStatement
├─ Name: IdentifierExpression: SIZE
├─ Modifiers: COMPTIME
├─ Type: (inferred)
└─ Value: IntLiteralExpression: 2uz
BlockStatement
├─ ExpressionStatement
│   └─ Expr: IdentifierExpression: a
├─ ExpressionStatement
│   └─ Expr: IdentifierExpression: b
├─ ExpressionStatement
│   └─ Expr: IntLiteralExpression: 2
└─ ExpressionStatement
    └─ Expr: IdentifierExpression: c
ExpressionStatement
└─ Expr: WhileLoopExpression
    ├─ Condition: BoolExpression: true
    ├─ Continuation: AssignmentExpression (PLUS_ASSIGN)
    │   ├─ Assignee: IdentifierExpression: i
    │   └─ Value: IntLiteralExpression: 1
    ├─ Body: BlockStatement
    │   └─ ExpressionStatement
    │       └─ Expr: IdentifierExpression: a
    └─ Non-Break Clause: ReturnStatement
        └─ Value: IdentifierExpression: b
DeclStatement
├─ Name: IdentifierExpression: f_ptr
├─ Modifiers: MUT
├─ Type: ExplicitType (modifier: PTR)
│   └─ FunctionExpression
│       ├─ Parameters:
│       │   ├─ Param (x):
│       │   │   └─ Type: ExplicitType (modifier: REF)
│       │   │       └─ IdentifierExpression: a
│       │   └─ Param (y):
│       │       └─ Type: ExplicitType (modifier: MUT_PTR)
│       │           └─ IdentifierExpression: B
│       ├─ Variadic: true
│       └─ Returns: ExplicitType (modifier: REF)
│           └─ ArrayType
│               ├─ Dimensions: IntLiteralExpression: 0x2uz
│               ├─ Null terminated: false
│               └─ ExplicitType (modifier: VALUE)
│                   └─ ArrayType
│                       ├─ Dimensions: IdentifierExpression: N
│                       ├─ Null terminated: false
│                       └─ ExplicitType (modifier: PTR)
│                           └─ IdentifierExpression: E
└─ Value: UndefinedExpression
ExpressionStatement
└─ Expr: DotExpression (DOT)
    ├─ Object: DotExpression (DOT)
    │   ├─ Object: IdentifierExpression: A
    │   └─ Member: IdentifierExpression: B
    └─ Member: IdentifierExpression: C
ExpressionStatement
└─ Expr: StructExpression
    ├─ Extern: false
    ├─ Packed: false
    └─ Members:
        ├─ DeclStatement
        │   ├─ Name: IdentifierExpression: a
        │   ├─ Modifiers: MUT
        │   ├─ Type: ExplicitType (modifier: VALUE)
        │   │   └─ IdentifierExpression: Foo
        │   └─ Value: IdentifierExpression: bar
        └─ DeclStatement
            ├─ Name: IdentifierExpression: b
            ├─ Modifiers: COMPTIME
            ├─ Type: (inferred)
            └─ Value: FunctionExpression
                ├─ Self: this (modifier: MUT_PTR)
                ├─ Parameters:
                │   ├─ Param:
                │   │   ├─ Name: IdentifierExpression: a
                │   │   └─ Type: ExplicitType (modifier: VALUE)
                │   │       └─ IdentifierExpression: A
                │   └─ Param:
                │       ├─ Name: IdentifierExpression: b
                │       └─ Type: ExplicitType (modifier: PTR)
                │           └─ IdentifierExpression: B
                ├─ Variadic: false
                ├─ Move: false
                ├─ CallConv: auto
                ├─ Returns: ExplicitType (modifier: VALUE)
                │   └─ IdentifierExpression: C
                └─ Body: BlockStatement
                    └─ ExpressionStatement
                        └─ Expr: IdentifierExpression: c
ExpressionStatement
└─ Expr: ReferenceExpression (BW_AND)
    └─ Operand: IdentifierExpression: a
ExpressionStatement
└─ Expr: ReferenceExpression (AND_MUT)
    └─ Operand: IdentifierExpression: b
ExpressionStatement
└─ Expr: DereferenceExpression (STAR)
    └─ Operand: IdentifierExpression: a
ExpressionStatement
└─ Expr: MatchExpression
    ├─ Matcher: IdentifierExpression: a
    └─ Arms:
        ├─ Arm:
        │   ├─ Pattern: BoundPatternExpression
        │   │   ├─ Capture: c (modifier: VALUE)
        │   │   └─ Pattern: IdentifierExpression: b
        │   └─ Dispatch: ExpressionStatement
        │       └─ Expr: IdentifierExpression: d
        ├─ Arm:
        │   ├─ Pattern: IdentifierExpression: e
        │   └─ Dispatch: ExpressionStatement
        │       └─ Expr: IdentifierExpression: f
        ├─ Arm:
        │   ├─ Pattern: IdentifierExpression: g
        │   └─ Dispatch: ExpressionStatement
        │       └─ Expr: IdentifierExpression: h
        └─ Catch-All Arm:
            ├─ Pattern: <discarded>
            └─ Dispatch: ExpressionStatement
                └─ Expr: IdentifierExpression: d
ExpressionStatement
└─ Expr: MatchExpression (comptime)
    ├─ Matcher: IdentifierExpression: a
    └─ Arms:
        ├─ Arm:
        │   ├─ Pattern: BoundPatternExpression
        │   │   ├─ Capture: c (modifier: VALUE)
        │   │   └─ Pattern: IdentifierExpression: b
        │   └─ Dispatch: ExpressionStatement
        │       └─ Expr: IdentifierExpression: d
        └─ Catch-All Arm:
            ├─ Pattern: <discarded>
            └─ Dispatch: ExpressionStatement
                └─ Expr: IdentifierExpression: e
ExpressionStatement
└─ Expr: MatchExpression
    ├─ Matcher: IdentifierExpression: a
    └─ Arms:
        ├─ Arm:
        │   ├─ Pattern: RangeExpression (DOT_DOT)
        │   │   ├─ Lower: IntLiteralExpression: 1
        │   │   └─ Upper: IntLiteralExpression: 8
        │   └─ Dispatch: ExpressionStatement
        │       └─ Expr: IdentifierExpression: f
        ├─ Arm:
        │   ├─ Pattern: BoundPatternExpression
        │   │   ├─ Capture: g (modifier: VALUE)
        │   │   └─ Pattern: RangeExpression (DOT_DOT_EQ)
        │   │       ├─ Lower: IntLiteralExpression: 8
        │   │       └─ Upper: IntLiteralExpression: 16
        │   └─ Dispatch: ExpressionStatement
        │       └─ Expr: IdentifierExpression: h
        └─ Catch-All Arm:
            ├─ Pattern: <discarded>
            └─ Dispatch: ExpressionStatement
                └─ Expr: IdentifierExpression: i
ExpressionStatement
└─ Expr: MatchExpression
    ├─ Matcher: IdentifierExpression: a
    └─ Arms:
        ├─ Arm:
        │   ├─ Pattern: BoundPatternExpression
        │   │   ├─ Capture: d (modifier: VALUE)
        │   │   └─ Pattern: IdentifierExpression: b
        │   ├─ Pattern: BoundPatternExpression
        │   │   ├─ Capture: d (modifier: VALUE)
        │   │   └─ Pattern: IdentifierExpression: c
        │   ├─ Pattern: BoundPatternExpression
        │   │   ├─ Capture: d (modifier: VALUE)
        │   │   └─ Pattern: RangeExpression (DOT_DOT)
        │   │       ├─ Lower: IntLiteralExpression: 1
        │   │       └─ Upper: IntLiteralExpression: 4
        │   └─ Dispatch: ExpressionStatement
        │       └─ Expr: IdentifierExpression: e
        └─ Catch-All Arm:
            ├─ Pattern: <discarded>
            └─ Dispatch: ExpressionStatement
                └─ Expr: IdentifierExpression: f
ExpressionStatement
└─ Expr: MatchExpression
    ├─ Matcher: IdentifierExpression: a
    └─ Arms:
        ├─ Arm:
        │   ├─ Pattern: CallExpression
        │   │   ├─ Callee: ImplicitAccessExpression
        │   │   │   └─ Member: IdentifierExpression: b
        │   │   └─ Arguments:
        │   │       └─ CallExpression
        │   │           ├─ Callee: ImplicitAccessExpression
        │   │           │   └─ Member: IdentifierExpression: c
        │   │           └─ Arguments:
        │   │               └─ CapturePatternExpression
        │   │                   └─ Capture: d (modifier: VALUE)
        │   └─ Dispatch: ExpressionStatement
        │       └─ Expr: IdentifierExpression: e
        ├─ Arm:
        │   ├─ Pattern: Initializer Expression:
        │   │   ├─ Object Type: <inferred>
        │   │   └─ Initializers:
        │   │       ├─ Initializer:
        │   │       │   ├─ Member: ImplicitAccessExpression
        │   │       │   │   └─ Member: IdentifierExpression: f
        │   │       │   └─ Value: IntLiteralExpression: 0
        │   │       └─ Initializer:
        │   │           ├─ Member: ImplicitAccessExpression
        │   │           │   └─ Member: IdentifierExpression: g
        │   │           └─ Value: CapturePatternExpression
        │   │               └─ Capture: h (modifier: REF)
        │   ├─ Guard: IdentifierExpression: i
        │   └─ Dispatch: ExpressionStatement
        │       └─ Expr: IdentifierExpression: j
        ├─ Arm:
        │   ├─ Pattern: Initializer Expression:
        │   │   ├─ Object Type: <inferred>
        │   │   └─ Initializers:
        │   │       ├─ Initializer:
        │   │       │   └─ Value: CapturePatternExpression
        │   │       │       └─ Capture: k (modifier: VALUE)
        │   │       └─ Initializer:
        │   │           └─ Value: CapturePatternExpression (bare)
        │   │               └─ Capture: <discarded>
        │   └─ Dispatch: ExpressionStatement
        │       └─ Expr: IdentifierExpression: l
        ├─ Arm:
        │   ├─ Pattern: BoundPatternExpression
        │   │   ├─ Capture: n (modifier: VALUE)
        │   │   └─ Pattern: ImplicitAccessExpression
        │   │       └─ Member: IdentifierExpression: m
        │   └─ Dispatch: ExpressionStatement
        │       └─ Expr: IdentifierExpression: o
        └─ Catch-All Arm:
            ├─ Pattern: <discarded>
            └─ Dispatch: ExpressionStatement
                └─ Expr: IdentifierExpression: p
ExpressionStatement
└─ Expr: InfiniteLoopExpression
    └─ ExpressionStatement
        └─ Expr: IdentifierExpression: a
ExpressionStatement
└─ Expr: AssignmentExpression (ASSIGN)
    ├─ Assignee: DereferenceExpression (STAR)
    │   └─ Operand: IndexExpression
    │       ├─ Object: IndexExpression
    │       │   ├─ Object: IdentifierExpression: arr
    │       │   └─ Index: IdentifierExpression: i
    │       └─ Index: IdentifierExpression: j
    └─ Value: IntLiteralExpression: 2
ExpressionStatement
└─ Expr: IfExpression
    ├─ Comptime: false
    ├─ Condition: IdentifierExpression: a
    ├─ Consequence: BlockStatement
    │   └─ ExpressionStatement
    │       └─ Expr: IdentifierExpression: b
    └─ Alternate: BlockStatement
        └─ ExpressionStatement
            └─ Expr: IdentifierExpression: c
ExpressionStatement
└─ Expr: IfExpression
    ├─ Comptime: true
    ├─ Condition: IdentifierExpression: a
    └─ Consequence: BlockStatement
        └─ ExpressionStatement
            └─ Expr: IdentifierExpression: b
ExpressionStatement
└─ Expr: FunctionExpression
    ├─ Self: this (modifier: MUT_PTR)
    ├─ Parameters:
    │   ├─ Param:
    │   │   ├─ Name: IdentifierExpression: a
    │   │   └─ Type: ExplicitType (modifier: VALUE)
    │   │       └─ IdentifierExpression: A
    │   └─ Param:
    │       ├─ Name: IdentifierExpression: b
    │       └─ Type: ExplicitType (modifier: PTR)
    │           └─ IdentifierExpression: B
    ├─ Variadic: false
    ├─ Move: false
    ├─ CallConv: auto
    ├─ Returns: ExplicitType (modifier: VALUE)
    │   └─ IdentifierExpression: i32 (primitive)
    └─ Body: BlockStatement
        └─ ExpressionStatement
            └─ Expr: IdentifierExpression: c
ExpressionStatement
└─ Expr: ForLoopExpression
    ├─ Iterables:
    │   ├─ IdentifierExpression: arr
    │   ├─ IdentifierExpression: l
    │   └─ IdentifierExpression: p
    ├─ Captures:
    │   ├─ i (modifier: VALUE)
    │   ├─ j (modifier: MUT_REF)
    │   └─ <discarded>
    ├─ Body: BlockStatement
    │   └─ ExpressionStatement
    │       └─ Expr: IdentifierExpression: a
    └─ Non-Break: ReturnStatement
        └─ Value: IdentifierExpression: b
ExpressionStatement
└─ Expr: EnumExpression
    ├─ Underlying: ExplicitType (modifier: VALUE)
    │   └─ IdentifierExpression: u64 (primitive)
    ├─ Enumerations:
    │   ├─ Name: IdentifierExpression: A
    │   │   └─ Default: IntLiteralExpression: 1u64
    │   ├─ Name: IdentifierExpression: B
    │   │   └─ Default: IdentifierExpression: T
    │   └─ Name: IdentifierExpression: C
    └─ Non-Exhaustive: false
ExpressionStatement
└─ Expr: CallExpression
    ├─ Callee: IdentifierExpression: @as (builtin)
    └─ Arguments:
        ├─ IdentifierExpression: i32 (primitive)
        └─ IdentifierExpression: a
DeclStatement
├─ Name: IdentifierExpression: T
├─ Modifiers: COMPTIME
├─ Type: (inferred)
└─ Value: IdentifierExpression: i32 (primitive)
ExpressionStatement
└─ Expr: CallExpression
    ├─ Callee: IdentifierExpression: a
    └─ Arguments:
        ├─ ReferenceExpression (AND_MUT)
        │   └─ Operand: IdentifierExpression: r
        ├─ IdentifierExpression: t
        └─ AddressOfExpression (CARET)
            └─ Operand: ArrayExpression (type)
                ├─ Size: IdentifierExpression: N
                ├─ Null terminated: true
                └─ Type: ExplicitType (modifier: VALUE)
                    └─ IdentifierExpression: u8 (primitive)
ExpressionStatement
└─ Expr: ImplicitAccessExpression
    └─ Member: IdentifierExpression: a
ExpressionStatement
└─ Expr: UnionExpression
    ├─ Extern: false
    ├─ Packed: false
    ├─ Tag: enum
    └─ Fields:
        ├─ Field:
        │   ├─ Tag: IdentifierExpression: a
        │   └─ Type: ExplicitType (modifier: VALUE)
        │       └─ IdentifierExpression: i32 (primitive)
        └─ Field:
            ├─ Tag: IdentifierExpression: b
            └─ Type: ExplicitType (modifier: MUT_REF)
                └─ IdentifierExpression: T
ExpressionStatement
└─ Expr: DoWhileLoopExpression
    ├─ Body: BlockStatement
    │   └─ ExpressionStatement
    │       └─ Expr: IdentifierExpression: a
    └─ Condition: BoolExpression: true
ExpressionStatement
└─ Expr: IntLiteralExpression: 1i64
ExpressionStatement
└─ Expr: IntLiteralExpression: 2z
ExpressionStatement
└─ Expr: IntLiteralExpression: 3u32
ExpressionStatement
└─ Expr: IntLiteralExpression: 'a'
ExpressionStatement
└─ Expr: FloatLiteralExpression: 2.3f32
ExpressionStatement
└─ Expr: FloatLiteralExpression: 2.3
ExpressionStatement
└─ Expr: ArrayExpression
    ├─ Size: IntLiteralExpression: 1uz
    ├─ Null terminated: false
    ├─ Type: ExplicitType (modifier: VALUE)
    │   └─ IdentifierExpression: A
    └─ Items:
        └─ IdentifierExpression: a
ExpressionStatement
└─ Expr: DotExpression (DOT)
    ├─ Object: IdentifierExpression: a
    └─ Member: IdentifierExpression: b
ExpressionStatement
└─ Expr: RangeExpression (DOT_DOT)
    ├─ Lower: IdentifierExpression: a
    └─ Upper: IdentifierExpression: b
ExpressionStatement
└─ Expr: RangeExpression (DOT_DOT_EQ)
    ├─ Lower: IdentifierExpression: a
    └─ Upper: IdentifierExpression: b
DeclStatement
├─ Name: IdentifierExpression: a
├─ Modifiers: MUT
├─ Type: ExplicitType (modifier: VALUE)
│   └─ ArrayType
│       ├─ Dimensions: (slice)
│       ├─ Null terminated: false
│       └─ ExplicitType (modifier: VALUE)
│           └─ IdentifierExpression: i32 (primitive)
└─ Value: UndefinedExpression
BlockStatement
└─ <empty>
DeferStatement
└─ Deferred: ExpressionStatement
    └─ Expr: IntLiteralExpression: 3
ExpressionStatement
└─ Expr: Initializer Expression:
    ├─ Object Type: <inferred>
    └─ Initializers:
        └─ Initializer:
            ├─ Member: ImplicitAccessExpression
            │   └─ Member: IdentifierExpression: a
            └─ Value: IntLiteralExpression: 3
ExpressionStatement
└─ Expr: Initializer Expression:
    ├─ Object Type: IdentifierExpression: TT
    └─ Initializers:
        └─ Initializer:
            ├─ Member: ImplicitAccessExpression
            │   └─ Member: IdentifierExpression: adfasf
            └─ Value: IdentifierExpression: a
ExpressionStatement
└─ Expr: Initializer Expression:
    └─ Object Type: <inferred>
ExpressionStatement
└─ Expr: UnionExpression
    ├─ Extern: false
    ├─ Packed: false
    ├─ Tag: enum
    ├─ Fields:
    │   └─ Field:
    │       ├─ Tag: IdentifierExpression: a
    │       └─ Type: ExplicitType (modifier: VALUE)
    │           └─ StructExpression
    │               ├─ Extern: false
    │               ├─ Packed: false
    │               ├─ Fields:
    │               │   ├─ Name: IdentifierExpression: b
    │               │   │   ├─ Public: false
    │               │   │   ├─ Type: ExplicitType (modifier: VALUE)
    │               │   │   │   └─ IdentifierExpression: Foo
    │               │   │   └─ Default: IdentifierExpression: bar
    │               │   └─ Name: IdentifierExpression: c
    │               │       ├─ Public: true
    │               │       └─ Type: ExplicitType (modifier: VALUE)
    │               │           └─ IdentifierExpression: i32 (primitive)
    │               └─ Members:
    │                   └─ DeclStatement
    │                       ├─ Name: IdentifierExpression: d
    │                       ├─ Modifiers: MUT
    │                       ├─ Type: ExplicitType (modifier: VALUE)
    │                       │   └─ IdentifierExpression: u32 (primitive)
    │                       └─ Value: UndefinedExpression
    └─ Members:
        └─ DeclStatement
            ├─ Name: IdentifierExpression: b
            ├─ Modifiers: COMPTIME
            ├─ Type: (inferred)
            └─ Value: FunctionExpression
                ├─ Self: self (modifier: REF)
                ├─ Parameters:
                │   └─ Param:
                │       ├─ Name: IdentifierExpression: a
                │       └─ Type: ExplicitType (modifier: VALUE)
                │           └─ IdentifierExpression: A
                ├─ Variadic: false
                ├─ Move: false
                ├─ CallConv: auto
                ├─ Returns: ExplicitType (modifier: VALUE)
                │   └─ IdentifierExpression: C
                └─ Body: BlockStatement
                    └─ ExpressionStatement
                        └─ Expr: IdentifierExpression: c
ExpressionStatement
└─ Expr: EnumExpression
    ├─ Underlying: ExplicitType (modifier: VALUE)
    │   └─ IdentifierExpression: i64 (primitive)
    ├─ Enumerations:
    │   └─ Name: IdentifierExpression: A
    │       └─ Default: IntLiteralExpression: 2i64
    ├─ Non-Exhaustive: false
    └─ Members:
        └─ DeclStatement
            ├─ Name: IdentifierExpression: b
            ├─ Modifiers: COMPTIME
            ├─ Type: (inferred)
            └─ Value: FunctionExpression
                ├─ Self: self (modifier: REF)
                ├─ Parameters:
                │   └─ Param:
                │       ├─ Name: IdentifierExpression: a
                │       └─ Type: ExplicitType (modifier: VALUE)
                │           └─ IdentifierExpression: A
                ├─ Variadic: false
                ├─ Move: false
                ├─ CallConv: auto
                ├─ Returns: ExplicitType (modifier: VALUE)
                │   └─ IdentifierExpression: C
                └─ Body: BlockStatement
                    └─ ExpressionStatement
                        └─ Expr: IdentifierExpression: c
DeclStatement
├─ Name: IdentifierExpression: a
├─ Modifiers: COMPTIME
├─ Type: (inferred)
└─ Value: VoidExpression
TestStatement
├─ Description: dump
└─ Block: BlockStatement
    ├─ ImportStatement
    │   ├─ Public: false
    │   └─ Library: IdentifierExpression: other
    └─ ExpressionStatement
        └─ Expr: CallExpression
            ├─ Callee: DotExpression (DOT)
            │   ├─ Object: DotExpression (DOT)
            │   │   ├─ Object: IdentifierExpression: std
            │   │   └─ Member: IdentifierExpression: testing
            │   └─ Member: IdentifierExpression: expect
            └─ Arguments:
                └─ BinaryExpression (EQ)
                    ├─ LHS: IdentifierExpression: a
                    └─ RHS: BoolExpression: true
DeclStatement
├─ Name: IdentifierExpression: a
├─ Modifiers: MUT
├─ Type: ExplicitType (modifier: VALUE)
│   └─ CallExpression
│       ├─ Callee: DotExpression (DOT)
│       │   ├─ Object: IdentifierExpression: std
│       │   └─ Member: IdentifierExpression: ArrayList
│       └─ Arguments:
│           └─ IdentifierExpression: u8 (primitive)
└─ Value: UndefinedExpression
DeclStatement
├─ Name: IdentifierExpression: a
├─ Modifiers: MUT
├─ Type: ExplicitType (modifier: VALUE)
│   └─ DotExpression (DOT)
│       ├─ Object: IdentifierExpression: std
│       └─ Member: IdentifierExpression: Io
└─ Value: UndefinedExpression
DeclStatement
├─ Name: IdentifierExpression: a
├─ Modifiers: MUT
├─ Type: ExplicitType (modifier: VALUE)
│   └─ CallExpression
│       ├─ Callee: IdentifierExpression: List
│       └─ Arguments:
│           └─ IdentifierExpression: i32 (primitive)
└─ Value: UndefinedExpression
BreakStatement
├─ Label: IdentifierExpression: blk
└─ Value: IdentifierExpression: a
ExpressionStatement
└─ Expr: Label Expression:
    ├─ Label: IdentifierExpression: a
    └─ Body: BlockStatement
        └─ ContinueStatement
            └─ Label: IdentifierExpression: a
DeclStatement
├─ Name: IdentifierExpression: a
├─ Modifiers: COMPTIME|PUBLIC
├─ Type: (inferred)
└─ Value: AddressOfExpression (CARET)
    └─ Operand: AddressOfExpression (CARET)
        └─ Operand: IdentifierExpression: i32 (primitive)
ExpressionStatement
└─ Expr: FunctionExpression
    ├─ Self: self (modifier: VALUE)
    ├─ Variadic: false
    ├─ Move: false
    ├─ CallConv: auto
    ├─ Returns: ExplicitType (modifier: VALUE)
    │   └─ IdentifierExpression: i32 (primitive)
    └─ Body: BlockStatement
        └─ <empty>
ExpressionStatement
└─ Expr: IntLiteralExpression: '\n'
ExpressionStatement
└─ Expr: IntLiteralExpression: '\r'
ExpressionStatement
└─ Expr: IntLiteralExpression: '\t'
ExpressionStatement
└─ Expr: IntLiteralExpression: '\\'
ExpressionStatement
└─ Expr: IntLiteralExpression: '\''
ExpressionStatement
└─ Expr: IntLiteralExpression: '\0'
DeclStatement
├─ Name: IdentifierExpression: a
├─ Modifiers: MUT
├─ Type: ExplicitType (modifier: VALUE)
│   └─ IdentifierExpression: i32 (primitive)
└─ Value: UndefinedExpression
ExpressionStatement
└─ Expr: IntLiteralExpression: 0b00_11_00_11
ExpressionStatement
└─ Expr: AddressOfExpression (CARET_MUT)
    └─ Operand: IdentifierExpression: a
ExpressionStatement
└─ Expr: AddressOfExpression (CARET)
    └─ Operand: IdentifierExpression: a
ExpressionStatement
└─ Expr: CallExpression
    └─ Callee: IdentifierExpression: call
ExpressionStatement
└─ Expr: ArrayExpression
    ├─ Size: (inferred)
    ├─ Null terminated: false
    ├─ Type: ExplicitType (modifier: VALUE)
    │   └─ IdentifierExpression: i32 (primitive)
    └─ Items: <empty>
DeclStatement
├─ Name: IdentifierExpression: foo
├─ Modifiers: COMPTIME|EXTERN
└─ Type: ExplicitType (modifier: VALUE)
    └─ FunctionExpression
        ├─ Variadic: false
        └─ Returns: ExplicitType (modifier: VALUE)
            └─ IdentifierExpression: i32 (primitive)
DeclStatement
├─ Name: IdentifierExpression: bar
├─ Modifiers: COMPTIME|EXTERN
├─ Extern Target: StringExpression: kernel32
└─ Type: ExplicitType (modifier: VALUE)
    └─ FunctionExpression
        ├─ Variadic: false
        └─ Returns: ExplicitType (modifier: VALUE)
            └─ IdentifierExpression: void (primitive)
DeclStatement
├─ Name: IdentifierExpression: errno_loc
├─ Modifiers: COMPTIME|EXTERN
├─ Extern Target: StringExpression: c
├─ Link Name: StringExpression: __errno_location
└─ Type: ExplicitType (modifier: VALUE)
    └─ FunctionExpression
        ├─ Variadic: false
        └─ Returns: ExplicitType (modifier: MUT_PTR)
            └─ IdentifierExpression: i32
DeclStatement
├─ Name: IdentifierExpression: add
├─ Modifiers: COMPTIME|EXPORT
├─ Link Name: StringExpression: ghoti_add
├─ Type: (inferred)
└─ Value: FunctionExpression
    ├─ Parameters:
    │   └─ Param:
    │       ├─ Name: IdentifierExpression: a
    │       └─ Type: ExplicitType (modifier: VALUE)
    │           └─ IdentifierExpression: i32 (primitive)
    ├─ Variadic: false
    ├─ Move: false
    ├─ CallConv: auto
    ├─ Returns: ExplicitType (modifier: VALUE)
    │   └─ IdentifierExpression: i32 (primitive)
    └─ Body: BlockStatement
        └─ ReturnStatement
            └─ Value: IdentifierExpression: a
DeclStatement
├─ Name: IdentifierExpression: tls_ctr
├─ Modifiers: MUT|THREADLOCAL
├─ Type: ExplicitType (modifier: VALUE)
│   └─ IdentifierExpression: i32 (primitive)
└─ Value: IntLiteralExpression: 0
DeclStatement
├─ Name: IdentifierExpression: maybe
├─ Modifiers: COMPTIME|EXTERN|WEAK
└─ Type: ExplicitType (modifier: VALUE)
    └─ FunctionExpression
        ├─ Variadic: false
        └─ Returns: ExplicitType (modifier: VALUE)
            └─ IdentifierExpression: void (primitive)
DeclStatement
├─ Name: IdentifierExpression: mv
├─ Modifiers: COMPTIME
├─ Type: (inferred)
└─ Value: FunctionExpression
    ├─ Variadic: false
    ├─ Move: true
    ├─ CallConv: auto
    ├─ Returns: ExplicitType (modifier: VALUE)
    │   └─ IdentifierExpression: i32 (primitive)
    └─ Body: BlockStatement
        └─ ReturnStatement
            └─ Value: IntLiteralExpression: 0
DeclStatement
├─ Name: IdentifierExpression: stub
├─ Modifiers: COMPTIME
├─ Type: (inferred)
└─ Value: FunctionExpression
    ├─ Attributes:
    │   └─ Attribute: naked
    ├─ Variadic: false
    ├─ Move: false
    ├─ CallConv: auto
    ├─ Returns: ExplicitType (modifier: VALUE)
    │   └─ IdentifierExpression: void (primitive)
    └─ Body: BlockStatement
        └─ <empty>
DeclStatement
├─ Name: IdentifierExpression: cb
├─ Modifiers: COMPTIME
├─ Type: (inferred)
└─ Value: FunctionExpression
    ├─ Variadic: false
    ├─ Move: false
    ├─ CallConv: stdcall
    ├─ Returns: ExplicitType (modifier: VALUE)
    │   └─ IdentifierExpression: void (primitive)
    └─ Body: BlockStatement
        └─ <empty>
DeclStatement
├─ Name: IdentifierExpression: ExS
├─ Modifiers: COMPTIME
├─ Type: (inferred)
└─ Value: StructExpression
    ├─ Extern: true
    ├─ Packed: false
    └─ Fields:
        └─ Name: IdentifierExpression: a
            ├─ Public: false
            └─ Type: ExplicitType (modifier: VALUE)
                └─ IdentifierExpression: i32 (primitive)
DeclStatement
├─ Name: IdentifierExpression: ExPS
├─ Modifiers: COMPTIME
├─ Type: (inferred)
└─ Value: StructExpression
    ├─ Extern: true
    ├─ Packed: true
    └─ Fields:
        ├─ Name: IdentifierExpression: a
        │   ├─ Public: false
        │   └─ Type: ExplicitType (modifier: VALUE)
        │       └─ IdentifierExpression: i32 (primitive)
        └─ Name: IdentifierExpression: b
            ├─ Public: false
            └─ Type: ExplicitType (modifier: VALUE)
                └─ IdentifierExpression: u8 (primitive)
ExpressionStatement
└─ Expr: StructExpression
    ├─ Extern: false
    ├─ Packed: true
    └─ Fields:
        ├─ Name: IdentifierExpression: a
        │   ├─ Public: false
        │   ├─ Type: ExplicitType (modifier: VALUE)
        │   │   └─ IdentifierExpression: i32 (primitive)
        │   └─ Alignment: IntLiteralExpression: 4
        ├─ Name: IdentifierExpression: b
        │   ├─ Public: false
        │   ├─ Type: ExplicitType (modifier: VALUE)
        │   │   └─ IdentifierExpression: u8 (primitive)
        │   └─ Alignment: IntLiteralExpression: 8
        └─ Name: IdentifierExpression: c
            ├─ Public: false
            ├─ Type: ExplicitType (modifier: VALUE)
            │   └─ IdentifierExpression: i32 (primitive)
            └─ Alignment: IntLiteralExpression: 16
ExpressionStatement
└─ Expr: UnionExpression
    ├─ Extern: false
    ├─ Packed: false
    ├─ Tag: enum
    └─ Fields:
        ├─ Field:
        │   ├─ Tag: IdentifierExpression: a
        │   ├─ Type: ExplicitType (modifier: VALUE)
        │   │   └─ IdentifierExpression: i32 (primitive)
        │   └─ Alignment: IntLiteralExpression: 16
        └─ Field:
            ├─ Tag: IdentifierExpression: b
            └─ Type: ExplicitType (modifier: MUT_REF)
                └─ IdentifierExpression: T
DeclStatement
├─ Name: IdentifierExpression: ExU
├─ Modifiers: COMPTIME
├─ Type: (inferred)
└─ Value: UnionExpression
    ├─ Extern: true
    ├─ Packed: false
    ├─ Tag: none
    └─ Fields:
        ├─ Field:
        │   ├─ Tag: IdentifierExpression: a
        │   ├─ Type: ExplicitType (modifier: VALUE)
        │   │   └─ IdentifierExpression: i32 (primitive)
        │   └─ Alignment: IntLiteralExpression: 8
        └─ Field:
            ├─ Tag: IdentifierExpression: b
            └─ Type: ExplicitType (modifier: VALUE)
                └─ IdentifierExpression: u8 (primitive)
ExpressionStatement
└─ Expr: AsmExpression
    ├─ Template: StringExpression: syscall
    ├─ ResultType: (none)
    ├─ Outputs: <empty>
    ├─ Inputs:
    │   ├─ StringExpression: {rax}
    │   │   └─ Value: IdentifierExpression: n
    │   └─ StringExpression: {rdi}
    │       └─ Value: IdentifierExpression: fd
    ├─ Clobbers:
    │   ├─ StringExpression: rcx
    │   ├─ StringExpression: r11
    │   └─ StringExpression: memory
    └─ Options: VOLATILE
ExpressionStatement
└─ Expr: AsmExpression
    ├─ Template: StringExpression: rdtsc
    ├─ ResultType: ExplicitType (modifier: VALUE)
    │   └─ IdentifierExpression: u32 (primitive)
    ├─ Outputs:
    │   └─ StringExpression: ={eax}
    │       └─ Value: _ (result slot)
    ├─ Inputs: <empty>
    ├─ Clobbers: <empty>
    └─ Options: VOLATILE
ExpressionStatement
└─ Expr: AsmExpression
    ├─ Template: StringExpression: mov %0, %1
    ├─ ResultType: (none)
    ├─ Outputs:
    │   └─ StringExpression: =r
    │       └─ Value: IdentifierExpression: dst
    ├─ Inputs:
    │   └─ StringExpression: r
    │       └─ Value: IdentifierExpression: src
    ├─ Clobbers: <empty>
    └─ Options: <none>
ExpressionStatement
└─ Expr: UnwrapExpression (QUESTION)
    └─ Operand: IdentifierExpression: a
ExpressionStatement
└─ Expr: UnwrapExpression (BANG)
    └─ Operand: IdentifierExpression: b
DeclStatement
├─ Name: IdentifierExpression: IMark
├─ Modifiers: COMPTIME
├─ Type: (inferred)
└─ Value: InterfaceExpression
DeclStatement
├─ Name: IdentifierExpression: IW
├─ Modifiers: COMPTIME
├─ Type: (inferred)
└─ Value: InterfaceExpression
    ├─ AssociatedTypes:
    │   ├─ AssociatedType:
    │   │   ├─ Name: IdentifierExpression: E
    │   │   └─ Annotation: ExplicitType (modifier: VALUE)
    │   │       └─ IdentifierExpression: type
    │   └─ AssociatedType:
    │       ├─ Name: IdentifierExpression: I
    │       ├─ Annotation: ExplicitType (modifier: VALUE)
    │       │   └─ IdentifierExpression: type
    │       └─ Default: ExplicitType (modifier: VALUE)
    │           └─ IdentifierExpression: u8 (primitive)
    ├─ AssociatedConsts:
    │   └─ AssociatedConst:
    │       ├─ Name: IdentifierExpression: cap
    │       ├─ Type: ExplicitType (modifier: VALUE)
    │       │   └─ IdentifierExpression: usize (primitive)
    │       └─ Default: IntLiteralExpression: 4096
    └─ Methods:
        ├─ Method (kind: required, visibility: pub)
        │   ├─ Name: IdentifierExpression: write
        │   └─ Signature: FunctionExpression
        │       ├─ Self: self (modifier: MUT_REF)
        │       ├─ Parameters:
        │       │   └─ Param:
        │       │       ├─ Name: IdentifierExpression: b
        │       │       └─ Type: ExplicitType (modifier: VALUE)
        │       │           └─ ArrayType
        │       │               ├─ Dimensions: (slice)
        │       │               ├─ Null terminated: false
        │       │               └─ ExplicitType (modifier: VALUE)
        │       │                   └─ IdentifierExpression: u8 (primitive)
        │       ├─ Variadic: false
        │       ├─ Move: false
        │       ├─ CallConv: auto
        │       ├─ Returns: ExplicitType (modifier: VALUE)
        │       │   └─ IdentifierExpression: E
        ├─ Method (kind: required, visibility: sealed)
        │   ├─ Name: IdentifierExpression: dbg
        │   └─ Signature: FunctionExpression
        │       ├─ Self: self (modifier: REF)
        │       ├─ Variadic: false
        │       ├─ Move: false
        │       ├─ CallConv: auto
        │       ├─ Returns: ExplicitType (modifier: VALUE)
        │       │   └─ ArrayType
        │       │       ├─ Dimensions: (slice)
        │       │       ├─ Null terminated: false
        │       │       └─ ExplicitType (modifier: VALUE)
        │       │           └─ IdentifierExpression: u8 (primitive)
        └─ Method (kind: default, visibility: pub)
            ├─ Name: IdentifierExpression: writeAll
            └─ Signature: FunctionExpression
                ├─ Self: self (modifier: MUT_REF)
                ├─ Parameters:
                │   └─ Param:
                │       ├─ Name: IdentifierExpression: b
                │       └─ Type: ExplicitType (modifier: VALUE)
                │           └─ ArrayType
                │               ├─ Dimensions: (slice)
                │               ├─ Null terminated: false
                │               └─ ExplicitType (modifier: VALUE)
                │                   └─ IdentifierExpression: u8 (primitive)
                ├─ Variadic: false
                ├─ Move: false
                ├─ CallConv: auto
                ├─ Returns: ExplicitType (modifier: VALUE)
                │   └─ IdentifierExpression: E
                └─ Body: BlockStatement
                    └─ ReturnStatement
                        └─ Value: CallExpression
                            ├─ Callee: DotExpression (DOT)
                            │   ├─ Object: IdentifierExpression: self
                            │   └─ Member: IdentifierExpression: write
                            └─ Arguments:
                                └─ IdentifierExpression: b
ImplStatement
├─ Kind: inherent
├─ Target: ExplicitType (modifier: VALUE)
│   └─ IdentifierExpression: File
└─ Members:
    └─ DeclStatement
        ├─ Name: IdentifierExpression: fromRaw
        ├─ Modifiers: COMPTIME|PUBLIC
        ├─ Type: (inferred)
        └─ Value: FunctionExpression
            ├─ Parameters:
            │   └─ Param:
            │       ├─ Name: IdentifierExpression: fd
            │       └─ Type: ExplicitType (modifier: VALUE)
            │           └─ IdentifierExpression: i32 (primitive)
            ├─ Variadic: false
            ├─ Move: false
            ├─ CallConv: auto
            ├─ Returns: ExplicitType (modifier: VALUE)
            │   └─ CallExpression
            │       └─ Callee: IdentifierExpression: @This (builtin)
            └─ Body: BlockStatement
                └─ ReturnStatement
                    └─ Value: Initializer Expression:
                        ├─ Object Type: <inferred>
                        └─ Initializers:
                            └─ Initializer:
                                ├─ Member: ImplicitAccessExpression
                                │   └─ Member: IdentifierExpression: fd
                                └─ Value: IdentifierExpression: fd
ImplStatement
├─ Kind: trait
├─ Interface: ExplicitType (modifier: VALUE)
│   └─ IdentifierExpression: IW
├─ Target: ExplicitType (modifier: VALUE)
│   └─ IdentifierExpression: File
└─ Members:
    └─ DeclStatement
        ├─ Name: IdentifierExpression: write
        ├─ Modifiers: COMPTIME|PUBLIC
        ├─ Type: (inferred)
        └─ Value: FunctionExpression
            ├─ Self: self (modifier: MUT_REF)
            ├─ Parameters:
            │   └─ Param:
            │       ├─ Name: IdentifierExpression: b
            │       └─ Type: ExplicitType (modifier: VALUE)
            │           └─ ArrayType
            │               ├─ Dimensions: (slice)
            │               ├─ Null terminated: false
            │               └─ ExplicitType (modifier: VALUE)
            │                   └─ IdentifierExpression: u8 (primitive)
            ├─ Variadic: false
            ├─ Move: false
            ├─ CallConv: auto
            ├─ Returns: ExplicitType (modifier: VALUE)
            │   └─ IdentifierExpression: E
            └─ Body: BlockStatement
                └─ ExpressionStatement
                    └─ Expr: IdentifierExpression: c
ImplStatement
├─ Kind: inherent
├─ Parameters:
│   └─ Param:
│       ├─ Name: IdentifierExpression: H
│       └─ Type: ExplicitType (modifier: VALUE)
│           └─ IdentifierExpression: type
├─ Target: ExplicitType (modifier: VALUE)
│   └─ CallExpression
│       ├─ Callee: IdentifierExpression: Buf
│       └─ Arguments:
│           └─ IdentifierExpression: H
└─ Members:
    └─ DeclStatement
        ├─ Name: IdentifierExpression: make
        ├─ Modifiers: COMPTIME|PUBLIC
        ├─ Type: (inferred)
        └─ Value: FunctionExpression
            ├─ Parameters:
            │   └─ Param:
            │       ├─ Name: IdentifierExpression: raw
            │       └─ Type: ExplicitType (modifier: VALUE)
            │           └─ IdentifierExpression: H
            ├─ Variadic: false
            ├─ Move: false
            ├─ CallConv: auto
            ├─ Returns: ExplicitType (modifier: VALUE)
            │   └─ CallExpression
            │       └─ Callee: IdentifierExpression: @This (builtin)
            └─ Body: BlockStatement
                └─ ReturnStatement
                    └─ Value: Initializer Expression:
                        ├─ Object Type: <inferred>
                        └─ Initializers:
                            └─ Initializer:
                                ├─ Member: ImplicitAccessExpression
                                │   └─ Member: IdentifierExpression: h
                                └─ Value: IdentifierExpression: raw
DeclStatement
├─ Name: IdentifierExpression: useDyn
├─ Modifiers: COMPTIME
├─ Type: (inferred)
└─ Value: FunctionExpression
    ├─ Parameters:
    │   ├─ Param:
    │   │   ├─ Name: IdentifierExpression: w
    │   │   └─ Type: ExplicitType (modifier: MUT_REF)
    │   │       └─ DynType
    │   │           └─ Interface: ExplicitType (modifier: VALUE)
    │   │               └─ DotExpression (DOT)
    │   │                   ├─ Object: IdentifierExpression: io
    │   │                   └─ Member: IdentifierExpression: Writer
    │   └─ Param:
    │       ├─ Name: IdentifierExpression: x
    │       └─ Type: ExplicitType (modifier: PTR)
    │           └─ DynType
    │               ├─ Bindings:
    │               │   └─ Binding:
    │               │       ├─ Name: IdentifierExpression: E
    │               │       └─ Type: ExplicitType (modifier: VALUE)
    │               │           └─ IdentifierExpression: i32 (primitive)
    │               └─ Interface: ExplicitType (modifier: VALUE)
    │                   └─ IdentifierExpression: IW
    ├─ Variadic: false
    ├─ Move: false
    ├─ CallConv: auto
    ├─ Returns: ExplicitType (modifier: VALUE)
    │   └─ IdentifierExpression: void (primitive)
    └─ Body: BlockStatement
        └─ ExpressionStatement
            └─ Expr: IdentifierExpression: c
)"
