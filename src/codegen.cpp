// codegen.cpp — LLVM IRBuilder-based code generator for Tyger.
//
// This file intentionally uses C++ LLVM API idioms (namespaces, method calls,
// std::string, std::map). Everything else in the compiler is C-style; this
// file is the isolated exception because the LLVM C++ API requires it.

#include "codegen.h"

// Suppress warnings from LLVM headers (not our code)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Verifier.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Type.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/TargetParser/Host.h>

#pragma clang diagnostic pop

#include <map>
#include <string>
#include <cstring>
#include <cstdio>

// ---------------------------------------------------------------------------
// Codegen state
// ---------------------------------------------------------------------------

struct LoopContext {
    llvm::BasicBlock *header; // continue jumps here
    llvm::BasicBlock *exit;   // break jumps here
};

struct Codegen {
    llvm::LLVMContext               ctx;
    llvm::Module                    mod;
    llvm::IRBuilder<>               builder;
    Arena                          *arena;
    char                            errbuf[512];

    std::map<std::string, llvm::AllocaInst *> locals;
    std::vector<LoopContext>                  loop_stack;
    // Maps struct type name → LLVM StructType* (populated by gen_struct_decl)
    std::map<std::string, llvm::StructType *> struct_types;
    // Tyger return type of the function being generated
    Type                                     *current_ret = nullptr;

    Codegen(const char *module_name, Arena *a)
        : ctx(), mod(module_name, ctx), builder(ctx), arena(a) {
        errbuf[0] = '\0';
    }
};

// ---------------------------------------------------------------------------
// Type mapping: Tyger Type* → llvm::Type*
// ---------------------------------------------------------------------------

// True if the block already ends in a terminator (ret, br, unreachable).
// LLVM 23's getTerminator() asserts on unterminated blocks, so check directly.
static bool block_terminated(const llvm::BasicBlock *bb) {
    return !bb->empty() && bb->back().isTerminator();
}

// Get the LLVM StructType* for a Tyger struct type (must have been declared first)
static llvm::StructType *get_llvm_struct_type(Codegen &cg, const Type *type) {
    std::string name(type->struct_.name.data, type->struct_.name.len);
    auto it = cg.struct_types.find(name);
    if (it != cg.struct_types.end()) return it->second;
    // Shouldn't happen after typechecking, but return opaque struct as fallback
    return llvm::StructType::create(cg.ctx, name);
}

static llvm::Type *llvm_type(Codegen &cg, const Type *type);

// The in-memory layout of a value of this type: struct values are stored
// inline, everything else matches llvm_type.
static llvm::Type *llvm_storage_type(Codegen &cg, const Type *type) {
    if (type && type->kind == TY_STRUCT) return get_llvm_struct_type(cg, type);
    return llvm_type(cg, type);
}

static llvm::Type *llvm_type(Codegen &cg, const Type *type) {
    if (!type) return llvm::Type::getVoidTy(cg.ctx);

    switch (type->kind) {
        case TY_BOOL:   return llvm::Type::getInt1Ty(cg.ctx);
        case TY_STRING: return llvm::PointerType::getUnqual(cg.ctx);
        case TY_PTR:    return llvm::PointerType::getUnqual(cg.ctx);
        case TY_INT:
            switch (type->integer.bits) {
                case 8:   return llvm::Type::getInt8Ty(cg.ctx);
                case 16:  return llvm::Type::getInt16Ty(cg.ctx);
                case 32:  return llvm::Type::getInt32Ty(cg.ctx);
                case 64:  return llvm::Type::getInt64Ty(cg.ctx);
                case 128: return llvm::Type::getInt128Ty(cg.ctx);
                default:  return llvm::Type::getInt64Ty(cg.ctx);
            }
        case TY_FLOAT:
            switch (type->floating.bits) {
                case 32: return llvm::Type::getFloatTy(cg.ctx);
                case 64: return llvm::Type::getDoubleTy(cg.ctx);
                default: return llvm::Type::getDoubleTy(cg.ctx);
            }
        case TY_FUNCTION:
        case TY_EXT_FUNCTION:
            // Functions are referenced by pointer in call expressions
            return llvm::PointerType::getUnqual(cg.ctx);
        case TY_STRUCT:
            // A struct-typed expression evaluates to a pointer to its storage.
            // Values are copied (memcpy) wherever they're bound, assigned,
            // passed or returned; see copy_struct.
            return llvm::PointerType::getUnqual(cg.ctx);
        case TY_UNTYPED_INT:
            // Fallback: untyped int → i64
            return llvm::Type::getInt64Ty(cg.ctx);
        case TY_UNTYPED_FLOAT:
            // Fallback: untyped float → double
            return llvm::Type::getDoubleTy(cg.ctx);
        case TY_OPTIONAL: {
            // ?&T (optional reference) is a nullable pointer — null means none.
            // Other optionals use a tagged struct { i1 has_value; T value },
            // holding struct values inline.
            if (type->optional.inner->kind == TY_REF)
                return llvm::PointerType::getUnqual(cg.ctx);
            llvm::Type *inner = llvm_storage_type(cg, type->optional.inner);
            std::vector<llvm::Type *> fields = {
                llvm::Type::getInt1Ty(cg.ctx), // has_value
                inner                           // value
            };
            return llvm::StructType::get(cg.ctx, fields);
        }
        case TY_REF:
            // &T is an opaque pointer — the pointed-to type is managed by alloc/free
            return llvm::PointerType::getUnqual(cg.ctx);
        case TY_COUNT:
            break;
    }
    return llvm::Type::getInt64Ty(cg.ctx); // fallback
}

// ---------------------------------------------------------------------------
// Forward declarations
// ---------------------------------------------------------------------------

static llvm::Value *gen_node(Codegen &cg, Node *node);

// ---------------------------------------------------------------------------
// Type coercion: emit widening/conversion instructions when is_assignable()
// allowed a value of `from_type` to be used where `to_type` is expected.
// Returns `val` unchanged when no conversion is needed.
// ---------------------------------------------------------------------------

static llvm::Value *coerce_value(Codegen &cg, llvm::Value *val,
                                  const Type *from_type, const Type *to_type) {
    if (!val || !from_type || !to_type) return val;
    if (from_type == to_type) return val;

    // Treat untyped as their concrete defaults for coercion purposes
    if (from_type->kind == TY_UNTYPED_INT)   from_type = TY_I64;
    if (from_type->kind == TY_UNTYPED_FLOAT) from_type = TY_F64;
    if (to_type->kind == TY_UNTYPED_INT)     to_type   = TY_I64;
    if (to_type->kind == TY_UNTYPED_FLOAT)   to_type   = TY_F64;
    if (from_type == to_type) return val;

    // U? → T?: same layout (e.g. Point? → mut Point?) needs no conversion;
    // otherwise convert the payload and keep the has_value flag.
    if (to_type->kind == TY_OPTIONAL && from_type->kind == TY_OPTIONAL) {
        llvm::Type *to_llvm = llvm_type(cg, to_type);
        if (to_llvm == val->getType()) return val;
        llvm::Value *has     = cg.builder.CreateExtractValue(val, {0}, "opt.has");
        llvm::Value *payload = cg.builder.CreateExtractValue(val, {1}, "opt.payload");
        payload = coerce_value(cg, payload, from_type->optional.inner, to_type->optional.inner);
        llvm::Value *out = llvm::UndefValue::get(to_llvm);
        out = cg.builder.CreateInsertValue(out, has, {0});
        return cg.builder.CreateInsertValue(out, payload, {1});
    }

    // T → T?: wrap the value into { i1 true, T value }
    if (to_type->kind == TY_OPTIONAL) {
        // ?&T is a nullable pointer — &T (a pointer) is already the right representation
        if (to_type->optional.inner->kind == TY_REF)
            return val; // pointer is already the right LLVM type
        // First coerce the value to the inner type if needed
        val = coerce_value(cg, val, from_type, to_type->optional.inner);
        // Struct values are carried as pointers; the optional holds the bytes
        if (to_type->optional.inner->kind == TY_STRUCT)
            val = cg.builder.CreateLoad(llvm_storage_type(cg, to_type->optional.inner),
                                        val, "opt.struct");
        llvm::Value *out = llvm::UndefValue::get(llvm_type(cg, to_type));
        out = cg.builder.CreateInsertValue(
            out, llvm::ConstantInt::get(llvm::Type::getInt1Ty(cg.ctx), 1), {0});
        return cg.builder.CreateInsertValue(out, val, {1}, "opt.val");
    }

    llvm::Type *target_llvm = llvm_type(cg, to_type);

    // int → float
    if (from_type->kind == TY_INT && to_type->kind == TY_FLOAT) {
        if (from_type->integer.signed_)
            return cg.builder.CreateSIToFP(val, target_llvm, "itof");
        else
            return cg.builder.CreateUIToFP(val, target_llvm, "uitof");
    }

    // float → wider float
    if (from_type->kind == TY_FLOAT && to_type->kind == TY_FLOAT &&
        to_type->floating.bits > from_type->floating.bits) {
        return cg.builder.CreateFPExt(val, target_llvm, "fpext");
    }

    // int → wider int (same signedness)
    if (from_type->kind == TY_INT && to_type->kind == TY_INT &&
        to_type->integer.bits > from_type->integer.bits) {
        if (from_type->integer.signed_)
            return cg.builder.CreateSExt(val, target_llvm, "sext");
        else
            return cg.builder.CreateZExt(val, target_llvm, "zext");
    }

    // unsigned → wider signed (e.g. u32 → i64)
    if (from_type->kind == TY_INT && to_type->kind == TY_INT &&
        !from_type->integer.signed_ && to_type->integer.signed_ &&
        to_type->integer.bits > from_type->integer.bits) {
        return cg.builder.CreateZExt(val, target_llvm, "zext");
    }

    return val; // no conversion needed (same type or already handled)
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

// Create an alloca in the entry block of the current function.
// Placing allocas in the entry block helps LLVM's mem2reg pass.
static llvm::AllocaInst *create_entry_alloca(Codegen & /*cg*/,
                                              llvm::Function *fn,
                                              llvm::Type *type,
                                              const char *name) {
    llvm::IRBuilder<> entry_builder(&fn->getEntryBlock(),
                                    fn->getEntryBlock().begin());
    return entry_builder.CreateAlloca(type, nullptr, name);
}

// Copy a struct value: `src` and `dst` both point to storage of `type`.
static void copy_struct(Codegen &cg, llvm::Value *dst, llvm::Value *src, const Type *type) {
    llvm::StructType *st = get_llvm_struct_type(cg, type);
    uint64_t size = cg.mod.getDataLayout().getTypeAllocSize(st);
    cg.builder.CreateMemCpy(dst, llvm::MaybeAlign(), src, llvm::MaybeAlign(), size);
}

// Store an aggregate struct value (e.g. a call result) into a fresh stack slot
// and return the slot, so it follows the "struct expression = pointer" rule.
static llvm::Value *spill_struct_value(Codegen &cg, llvm::Value *val, const Type *type,
                                       const char *name) {
    llvm::Function *fn = cg.builder.GetInsertBlock()->getParent();
    llvm::AllocaInst *slot = create_entry_alloca(cg, fn, get_llvm_struct_type(cg, type), name);
    cg.builder.CreateStore(val, slot);
    return slot;
}

// LLVM signature for a Tyger function type. Struct parameters are passed as
// pointers (the callee copies them); struct results are returned by value.
static llvm::FunctionType *llvm_fn_type(Codegen &cg, const Type *fn_type) {
    const TypeList *params;
    Type *ret;
    bool variadic = false;
    if (fn_type->kind == TY_EXT_FUNCTION) {
        params   = &fn_type->ext_function.params;
        ret      = fn_type->ext_function.ret;
        variadic = fn_type->ext_function.variadic;
    } else {
        params = &fn_type->function.params;
        ret    = fn_type->function.ret;
    }
    std::vector<llvm::Type *> param_types;
    for (size_t i = 0; i < params->len; i++)
        param_types.push_back(llvm_type(cg, params->data[i]));
    return llvm::FunctionType::get(llvm_storage_type(cg, ret), param_types, variadic);
}

// Declare (or reuse) libc abort(), used when an unwrap finds none.
static llvm::Function *get_abort(Codegen &cg) {
    llvm::Function *f = cg.mod.getFunction("abort");
    if (!f) {
        llvm::FunctionType *ft = llvm::FunctionType::get(llvm::Type::getVoidTy(cg.ctx), false);
        f = llvm::Function::Create(ft, llvm::Function::ExternalLinkage, "abort", cg.mod);
        f->addFnAttr(llvm::Attribute::NoReturn);
    }
    return f;
}

// Branch on `present`: continue in a new block if true, abort() if false.
static void emit_unwrap_check(Codegen &cg, llvm::Value *present) {
    llvm::Function *fn = cg.builder.GetInsertBlock()->getParent();
    llvm::BasicBlock *ok_bb   = llvm::BasicBlock::Create(cg.ctx, "unwrap.ok", fn);
    llvm::BasicBlock *fail_bb = llvm::BasicBlock::Create(cg.ctx, "unwrap.fail", fn);
    cg.builder.CreateCondBr(present, ok_bb, fail_bb);
    cg.builder.SetInsertPoint(fail_bb);
    llvm::Function *abort_fn = get_abort(cg);
    cg.builder.CreateCall(abort_fn->getFunctionType(), abort_fn, {});
    cg.builder.CreateUnreachable();
    cg.builder.SetInsertPoint(ok_bb);
}

// ---------------------------------------------------------------------------
// Statement generators
// ---------------------------------------------------------------------------

static llvm::Value *gen_extern_function_decl(Codegen &cg, AstExternFunctionDecl *node) {
    // node->type is the TY_EXT_FUNCTION resolved by the typechecker
    llvm::FunctionType *ft = llvm_fn_type(cg, node->type);
    std::string name(node->name.data, node->name.len);
    if (!cg.mod.getFunction(name))
        llvm::Function::Create(ft, llvm::Function::ExternalLinkage, name, cg.mod);
    return nullptr;
}

static llvm::Value *gen_function_decl(Codegen &cg, AstFunctionDecl *node) {
    // node->type is the TY_FUNCTION resolved by the typechecker
    Type *fn_tyger_type = node->type;
    llvm::FunctionType *ft = llvm_fn_type(cg, fn_tyger_type);

    std::string name(node->name.data, node->name.len);
    // Reuse forward declaration if already created in the pre-declaration pass
    llvm::Function *fn = cg.mod.getFunction(name);
    if (!fn)
        fn = llvm::Function::Create(ft, llvm::Function::ExternalLinkage, name, cg.mod);

    // Name the parameters
    size_t idx = 0;
    for (auto &arg : fn->args()) {
        std::string pname(node->params.data[idx].name.data,
                          node->params.data[idx].name.len);
        arg.setName(pname);
        idx++;
    }

    // Create entry basic block
    llvm::BasicBlock *entry_bb = llvm::BasicBlock::Create(cg.ctx, "entry", fn);
    cg.builder.SetInsertPoint(entry_bb);

    // Clear locals for this function
    cg.locals.clear();
    cg.current_ret = fn_tyger_type->function.ret;

    // Spill each param onto the stack so it's addressable
    idx = 0;
    for (auto &arg : fn->args()) {
        std::string pname(node->params.data[idx].name.data,
                          node->params.data[idx].name.len);
        Type *param_type = fn_tyger_type->function.params.data[idx];

        if (param_type->kind == TY_STRUCT) {
            // Struct params arrive as a pointer to the caller's value: copy it,
            // so the function has its own value and the caller's is untouched
            llvm::AllocaInst *slot = create_entry_alloca(
                cg, fn, get_llvm_struct_type(cg, param_type), pname.c_str());
            copy_struct(cg, slot, &arg, param_type);
            cg.locals[pname] = slot;
        } else {
            llvm::AllocaInst *alloca = create_entry_alloca(cg, fn, arg.getType(),
                                                            (pname + ".addr").c_str());
            cg.builder.CreateStore(&arg, alloca);
            cg.locals[pname] = alloca;
        }
        idx++;
    }

    // Generate body
    gen_node(cg, node->body);

    // If the last block has no terminator, add a default return
    llvm::BasicBlock *last_bb = cg.builder.GetInsertBlock();
    if (!block_terminated(last_bb)) {
        if (ft->getReturnType()->isVoidTy()) {
            cg.builder.CreateRetVoid();
        } else {
            cg.builder.CreateRet(llvm::Constant::getNullValue(ft->getReturnType()));
        }
    }

    return fn;
}

static llvm::Value *gen_var_decl(Codegen &cg, AstVarDecl *node) {
    llvm::Function *fn = cg.builder.GetInsertBlock()->getParent();

    llvm::Value *init_val = gen_node(cg, node->init);
    if (!init_val) return nullptr;

    // Coerce if the declared type differs from the init expression's type
    // (e.g. int literal assigned to f64 variable)
    if (node->init->type && node->type)
        init_val = coerce_value(cg, init_val, node->init->type, node->type);

    std::string name(node->name.data, node->name.len);

    // Struct variables own their storage: copy the initialiser's bytes in.
    if (node->type && node->type->kind == TY_STRUCT) {
        llvm::AllocaInst *slot = create_entry_alloca(
            cg, fn, get_llvm_struct_type(cg, node->type), name.c_str());
        copy_struct(cg, slot, init_val, node->type);
        cg.locals[name] = slot;
        return slot;
    }

    llvm::Type *ty = llvm_type(cg, node->type);
    llvm::AllocaInst *alloca = create_entry_alloca(cg, fn, ty, name.c_str());
    cg.builder.CreateStore(init_val, alloca);
    cg.locals[name] = alloca;
    return alloca;
}

static llvm::Value *gen_block(Codegen &cg, AstBlock *node) {
    llvm::Value *last = nullptr;
    for (size_t i = 0; i < node->body.len; i++) {
        last = gen_node(cg, node->body.data[i]);
        // If we just emitted a terminator (e.g. return), stop generating
        if (block_terminated(cg.builder.GetInsertBlock())) break;
    }
    return last;
}

static llvm::Value *gen_return(Codegen &cg, AstReturn *node) {
    llvm::Value *val = gen_node(cg, node->expr);
    if (!val) return nullptr;
    Type *ret_type = cg.current_ret;
    val = coerce_value(cg, val, node->expr->type, ret_type);
    // Struct results are returned by value: load the bytes from the pointer
    if (ret_type && ret_type->kind == TY_STRUCT)
        val = cg.builder.CreateLoad(get_llvm_struct_type(cg, ret_type), val, "ret.struct");
    return cg.builder.CreateRet(val);
}

static llvm::Value *gen_if(Codegen &cg, AstIf *node) {
    llvm::Value *cond = gen_node(cg, node->cond);
    if (!cond) return nullptr;

    // Condition must be i1; if it's wider (shouldn't happen after typechecking
    // but be safe), truncate it
    if (!cond->getType()->isIntegerTy(1)) {
        cond = cg.builder.CreateICmpNE(
            cond, llvm::Constant::getNullValue(cond->getType()), "cond");
    }

    llvm::Function *fn     = cg.builder.GetInsertBlock()->getParent();
    llvm::BasicBlock *then_bb  = llvm::BasicBlock::Create(cg.ctx, "then",  fn);
    llvm::BasicBlock *else_bb  = llvm::BasicBlock::Create(cg.ctx, "else");
    llvm::BasicBlock *merge_bb = llvm::BasicBlock::Create(cg.ctx, "merge");

    cg.builder.CreateCondBr(cond, then_bb, else_bb);

    // Then branch
    cg.builder.SetInsertPoint(then_bb);
    gen_node(cg, node->then);
    if (!block_terminated(cg.builder.GetInsertBlock()))
        cg.builder.CreateBr(merge_bb);

    // Else branch
    fn->insert(fn->end(), else_bb);
    cg.builder.SetInsertPoint(else_bb);
    if (node->else_) {
        gen_node(cg, node->else_);
    }
    if (!block_terminated(cg.builder.GetInsertBlock()))
        cg.builder.CreateBr(merge_bb);

    // Merge
    fn->insert(fn->end(), merge_bb);
    cg.builder.SetInsertPoint(merge_bb);
    return nullptr;
}

// ---------------------------------------------------------------------------
// Expression generators
// ---------------------------------------------------------------------------

static llvm::Value *gen_identifier(Codegen &cg, AstIdentifier *node) {
    std::string name(node->name.data, node->name.len);

    // Local variable — load from alloca (or return pointer for structs)
    auto it = cg.locals.find(name);
    if (it != cg.locals.end()) {
        llvm::AllocaInst *alloca = it->second;
        // A struct variable's slot is its storage; the expression is that pointer
        if (node->type && node->type->kind == TY_STRUCT) return alloca;
        return cg.builder.CreateLoad(alloca->getAllocatedType(), alloca, name.c_str());
    }

    // Global function — look up in the module
    llvm::Function *fn = cg.mod.getFunction(name);
    if (fn) return fn;

    snprintf(cg.errbuf, sizeof(cg.errbuf), "codegen: undefined symbol '%s'", name.c_str());
    return nullptr;
}

static llvm::Value *gen_numeric_literal(Codegen &cg, AstNumericLiteral *node) {
    const Type *t = node->type;
    // Untyped literals that weren't pinned by context fall back to i64/f64
    if (!t || t->kind == TY_UNTYPED_INT) {
        return llvm::ConstantInt::get(llvm::Type::getInt64Ty(cg.ctx),
                                      (uint64_t)(int64_t)node->value, true);
    }
    if (t->kind == TY_UNTYPED_FLOAT) {
        return llvm::ConstantFP::get(llvm::Type::getDoubleTy(cg.ctx), node->value);
    }
    if (t->kind == TY_FLOAT) {
        return llvm::ConstantFP::get(llvm_type(cg, t), node->value);
    }
    // Integer (any width/signedness)
    return llvm::ConstantInt::get(llvm_type(cg, t), (uint64_t)(int64_t)node->value,
                                  t->integer.signed_);
}

static llvm::Value *gen_string_literal(Codegen &cg, AstStringLiteral *node) {
    // arena-allocated null-terminated string value
    std::string s(node->value.data, node->value.len);
    return cg.builder.CreateGlobalString(s);
}

static llvm::Value *gen_boolean_literal(Codegen &cg, AstBooleanLiteral *node) {
    return llvm::ConstantInt::get(llvm::Type::getInt1Ty(cg.ctx),
                                  node->value ? 1 : 0);
}

static llvm::Value *gen_none_literal(Codegen &cg, Node *node) {
    if (!node->type || node->type->kind != TY_OPTIONAL) {
        snprintf(cg.errbuf, sizeof(cg.errbuf),
                 "codegen: none literal has no optional type (typechecker did not pin it)");
        return nullptr;
    }
    // ?&T is a nullable pointer — null means none
    if (node->type->optional.inner->kind == TY_REF)
        return llvm::ConstantPointerNull::get(
            llvm::PointerType::getUnqual(cg.ctx));
    // Value optional — zeroed tagged struct
    llvm::Type *opt_type = llvm_type(cg, node->type);
    return llvm::ConstantAggregateZero::get(opt_type);
}

// expr! — abort if none, otherwise produce the inner value.
static llvm::Value *gen_unwrap_expr(Codegen &cg, AstUnwrapExpr *node) {
    llvm::Value *opt_val = gen_node(cg, node->expr);
    if (!opt_val) return nullptr;

    Type *inner = node->expr->type->optional.inner;

    if (inner->kind == TY_REF) {
        // ?&T — nullable pointer: null means none, the pointer itself is the value
        llvm::Value *present = cg.builder.CreateICmpNE(
            opt_val, llvm::ConstantPointerNull::get(llvm::PointerType::getUnqual(cg.ctx)),
            "is_nonnull");
        emit_unwrap_check(cg, present);
        return opt_val;
    }

    // Value optional — tagged struct { i1 has_value; T value }
    llvm::Value *present = cg.builder.CreateExtractValue(opt_val, {0}, "has_value");
    emit_unwrap_check(cg, present);
    llvm::Value *val = cg.builder.CreateExtractValue(opt_val, {1}, "unwrapped");
    // Struct expressions are pointers: put the copied bytes in a temporary
    if (inner->kind == TY_STRUCT) return spill_struct_value(cg, val, inner, "unwrapped.tmp");
    return val;
}

static llvm::Value *gen_lvalue_ptr(Codegen &cg, Node *node);

// &expr — the address of a struct place
static llvm::Value *gen_addr_of(Codegen &cg, AstAddrOf *node) {
    return gen_lvalue_ptr(cg, node->expr);
}

// alloc T / alloc T{...} — calls malloc(sizeof(T)), returns T*
static llvm::Value *gen_alloc_expr(Codegen &cg, AstAllocExpr *node) {
    // node->type is &T (set by typechecker)
    Type *ref_type = node->type; // TY_REF
    Type *inner    = ref_type->ref.inner;

    // Get the LLVM type of the inner value
    llvm::Type *inner_llvm = nullptr;
    if (inner->kind == TY_STRUCT) {
        inner_llvm = get_llvm_struct_type(cg, inner);
    } else {
        inner_llvm = llvm_type(cg, inner);
    }

    // Compute sizeof via GEP trick: GEP null + 1 element, ptrtoint
    llvm::Value *null_ptr  = llvm::ConstantPointerNull::get(
        llvm::PointerType::getUnqual(cg.ctx));
    llvm::Value *size_gep  = cg.builder.CreateGEP(
        inner_llvm, null_ptr,
        llvm::ConstantInt::get(llvm::Type::getInt64Ty(cg.ctx), 1), "sizeof");
    llvm::Value *size_val  = cg.builder.CreatePtrToInt(
        size_gep, llvm::Type::getInt64Ty(cg.ctx), "sizeof.int");

    // Declare or reuse malloc
    llvm::Function *malloc_fn = cg.mod.getFunction("malloc");
    if (!malloc_fn) {
        llvm::FunctionType *ft = llvm::FunctionType::get(
            llvm::PointerType::getUnqual(cg.ctx),
            {llvm::Type::getInt64Ty(cg.ctx)}, false);
        malloc_fn = llvm::Function::Create(
            ft, llvm::Function::ExternalLinkage, "malloc", cg.mod);
    }
    llvm::Value *ptr = cg.builder.CreateCall(
        malloc_fn->getFunctionType(), malloc_fn, {size_val}, "alloc.ptr");

    // If there's a struct literal initialiser, write the fields
    if (node->init) {
        // node->init is an NK_STRUCT_LITERAL; its type is the struct type
        Type *struct_type = node->init->type;
        std::string sname(struct_type->struct_.name.data, struct_type->struct_.name.len);
        llvm::StructType *st = cg.struct_types[sname];

        AstStructLiteral *lit = (AstStructLiteral *)node->init;
        for (size_t i = 0; i < struct_type->struct_.fields->len; i++) {
            SV field_name = struct_type->struct_.fields->data[i].name;

            Node *val_node = nullptr;
            for (size_t j = 0; j < lit->fields.len; j++) {
                if (sv_eq(lit->fields.data[j].name, field_name)) {
                    val_node = lit->fields.data[j].value;
                    break;
                }
            }
            if (!val_node) continue;

            llvm::Value *val = gen_node(cg, val_node);
            if (!val) return nullptr;

            llvm::Value *field_ptr = cg.builder.CreateStructGEP(st, ptr, (unsigned)i);
            Type *ftype = struct_type->struct_.fields->data[i].type;

            if (ftype->kind == TY_STRUCT) {
                copy_struct(cg, field_ptr, val, ftype);
            } else {
                // Coerce value to field type if needed
                val = coerce_value(cg, val, val_node->type, ftype);
                cg.builder.CreateStore(val, field_ptr);
            }
        }
    }

    return ptr;
}

// free expr — calls libc free()
static llvm::Value *gen_free_stmt(Codegen &cg, AstFreeStmt *node) {
    llvm::Value *ptr = gen_node(cg, node->expr);
    if (!ptr) return nullptr;

    llvm::Function *free_fn = cg.mod.getFunction("free");
    if (!free_fn) {
        llvm::FunctionType *ft = llvm::FunctionType::get(
            llvm::Type::getVoidTy(cg.ctx),
            {llvm::PointerType::getUnqual(cg.ctx)}, false);
        free_fn = llvm::Function::Create(
            ft, llvm::Function::ExternalLinkage, "free", cg.mod);
    }
    cg.builder.CreateCall(free_fn->getFunctionType(), free_fn, {ptr});
    return nullptr;
}

static llvm::Value *gen_binary_expr(Codegen &cg, AstBinaryExpr *node) {
    llvm::Value *left  = gen_node(cg, node->left);
    llvm::Value *right = gen_node(cg, node->right);
    if (!left || !right) return nullptr;

    const char *op = node->op.data; // null-terminated (from token_type_name)

    bool is_float = (node->left->type && node->left->type->kind == TY_FLOAT) ||
                    (node->right->type && node->right->type->kind == TY_FLOAT);

    // Arithmetic
    if (strcmp(op, "+") == 0) return is_float ? cg.builder.CreateFAdd(left, right) : cg.builder.CreateAdd(left, right);
    if (strcmp(op, "-") == 0) return is_float ? cg.builder.CreateFSub(left, right) : cg.builder.CreateSub(left, right);
    if (strcmp(op, "*") == 0) return is_float ? cg.builder.CreateFMul(left, right) : cg.builder.CreateMul(left, right);
    if (strcmp(op, "/") == 0) return is_float ? cg.builder.CreateFDiv(left, right) : cg.builder.CreateSDiv(left, right);
    if (strcmp(op, "%") == 0) return is_float ? cg.builder.CreateFRem(left, right) : cg.builder.CreateSRem(left, right);

    // Comparisons
    bool left_signed = node->left->type && node->left->type->kind == TY_INT &&
                       node->left->type->integer.signed_;

    if (strcmp(op, "<")  == 0) return is_float ? cg.builder.CreateFCmpOLT(left, right) : (left_signed ? cg.builder.CreateICmpSLT(left, right) : cg.builder.CreateICmpULT(left, right));
    if (strcmp(op, ">")  == 0) return is_float ? cg.builder.CreateFCmpOGT(left, right) : (left_signed ? cg.builder.CreateICmpSGT(left, right) : cg.builder.CreateICmpUGT(left, right));
    if (strcmp(op, "<=") == 0) return is_float ? cg.builder.CreateFCmpOLE(left, right) : (left_signed ? cg.builder.CreateICmpSLE(left, right) : cg.builder.CreateICmpULE(left, right));
    if (strcmp(op, ">=") == 0) return is_float ? cg.builder.CreateFCmpOGE(left, right) : (left_signed ? cg.builder.CreateICmpSGE(left, right) : cg.builder.CreateICmpUGE(left, right));
    if (strcmp(op, "==") == 0) return is_float ? cg.builder.CreateFCmpOEQ(left, right) : cg.builder.CreateICmpEQ(left, right);
    if (strcmp(op, "!=") == 0) return is_float ? cg.builder.CreateFCmpONE(left, right) : cg.builder.CreateICmpNE(left, right);

    snprintf(cg.errbuf, sizeof(cg.errbuf), "codegen: unknown binary op '%s'", op);
    return nullptr;
}

// Return a pointer to the storage of a place (see is_place in the typechecker):
//   x        the variable's stack slot
//   e.f      the field inside e's storage (e is a place, or any expression
//            producing a reference)
//   o!       the payload inside an optional place, after checking it's there
// Returns nullptr and sets cg.errbuf on failure.
static llvm::Value *gen_lvalue_ptr(Codegen &cg, Node *node) {
    if (node->kind == NK_IDENTIFIER) {
        AstIdentifier *ident = (AstIdentifier *)node;
        std::string name(ident->name.data, ident->name.len);
        auto it = cg.locals.find(name);
        if (it == cg.locals.end()) {
            snprintf(cg.errbuf, sizeof(cg.errbuf),
                     "codegen: undefined variable '%s' in assignment", name.c_str());
            return nullptr;
        }
        return it->second;
    }

    if (node->kind == NK_FIELD_ACCESS) {
        AstFieldAccess *fa = (AstFieldAccess *)node;

        // Pointer to the containing struct: through a reference it's the
        // reference's value; for a struct value it's the value's own storage.
        Type *struct_type = fa->object->type;
        llvm::Value *obj_ptr;
        if (struct_type->kind == TY_REF) {
            obj_ptr = gen_node(cg, fa->object);
            struct_type = struct_type->ref.inner;
        } else {
            obj_ptr = gen_lvalue_ptr(cg, fa->object);
        }
        if (!obj_ptr) return nullptr;

        int idx = struct_field_index(struct_type, fa->field);
        if (idx < 0) {
            snprintf(cg.errbuf, sizeof(cg.errbuf), "codegen: unknown struct field");
            return nullptr;
        }
        return cg.builder.CreateStructGEP(get_llvm_struct_type(cg, struct_type), obj_ptr,
                                          (unsigned)idx);
    }

    if (node->kind == NK_UNWRAP_EXPR) {
        AstUnwrapExpr *uw = (AstUnwrapExpr *)node;
        Type *opt_type = uw->expr->type;
        // ?&T: the unwrapped pointer is the address of the referenced value
        if (opt_type->optional.inner->kind == TY_REF) return gen_node(cg, node);

        // Value optional: point into the optional's own storage, so writes stick
        llvm::Value *opt_ptr = gen_lvalue_ptr(cg, uw->expr);
        if (!opt_ptr) return nullptr;
        llvm::Type *opt_llvm = llvm_type(cg, opt_type);
        llvm::Value *has_ptr = cg.builder.CreateStructGEP(opt_llvm, opt_ptr, 0);
        llvm::Value *present = cg.builder.CreateLoad(llvm::Type::getInt1Ty(cg.ctx), has_ptr,
                                                     "has_value");
        emit_unwrap_check(cg, present);
        return cg.builder.CreateStructGEP(opt_llvm, opt_ptr, 1, "unwrapped.ptr");
    }

    snprintf(cg.errbuf, sizeof(cg.errbuf),
             "codegen: expression is not a valid lvalue (kind %d)", (int)node->kind);
    return nullptr;
}

static llvm::Value *gen_assignment_expr(Codegen &cg, AstAssignmentExpr *node) {
    llvm::Value *lhs_ptr = gen_lvalue_ptr(cg, node->left);
    if (!lhs_ptr) return nullptr;

    llvm::Value *rhs = gen_node(cg, node->right);
    if (!rhs) return nullptr;

    // Struct assignment copies the bytes
    if (node->left->type && node->left->type->kind == TY_STRUCT) {
        copy_struct(cg, lhs_ptr, rhs, node->left->type);
        return lhs_ptr;
    }

    // Coerce rhs to the lhs type if needed (e.g. int literal into a float field)
    if (node->right->type && node->left->type)
        rhs = coerce_value(cg, rhs, node->right->type, node->left->type);

    const char *op = node->op.data;

    // Compound assignments: load current value, apply op, store result
    if (strcmp(op, "=") != 0) {
        Type *ltype = node->left->type;
        llvm::Type *llvm_lt = llvm_type(cg, ltype);
        llvm::Value *cur = cg.builder.CreateLoad(llvm_lt, lhs_ptr);
        bool is_float = ltype && ltype->kind == TY_FLOAT;
        if      (strcmp(op, "+=") == 0) rhs = is_float ? cg.builder.CreateFAdd(cur, rhs) : cg.builder.CreateAdd(cur, rhs);
        else if (strcmp(op, "-=") == 0) rhs = is_float ? cg.builder.CreateFSub(cur, rhs) : cg.builder.CreateSub(cur, rhs);
        else if (strcmp(op, "*=") == 0) rhs = is_float ? cg.builder.CreateFMul(cur, rhs) : cg.builder.CreateMul(cur, rhs);
        else if (strcmp(op, "/=") == 0) rhs = is_float ? cg.builder.CreateFDiv(cur, rhs) : cg.builder.CreateSDiv(cur, rhs);
        else if (strcmp(op, "%=") == 0) rhs = is_float ? cg.builder.CreateFRem(cur, rhs) : cg.builder.CreateSRem(cur, rhs);
    }

    cg.builder.CreateStore(rhs, lhs_ptr);
    return rhs;
}

static llvm::Value *gen_call_expr(Codegen &cg, AstCallExpr *node) {
    llvm::Value *callee_val = gen_node(cg, node->callee);
    if (!callee_val) return nullptr;

    llvm::Function *callee_fn = llvm::dyn_cast<llvm::Function>(callee_val);
    if (!callee_fn) {
        snprintf(cg.errbuf, sizeof(cg.errbuf), "codegen: callee is not a function");
        return nullptr;
    }

    std::vector<llvm::Value *> args;
    for (size_t i = 0; i < node->args.len; i++) {
        llvm::Value *arg = gen_node(cg, node->args.data[i]);
        if (!arg) return nullptr;

        // Coerce argument to the expected parameter type
        Type *callee_type = node->callee->type;
        if (callee_type && callee_type->kind == TY_FUNCTION &&
            i < callee_type->function.params.len) {
            Type *param_type = callee_type->function.params.data[i];
            Type *arg_type   = node->args.data[i]->type;
            arg = coerce_value(cg, arg, arg_type, param_type);
        } else if (callee_type && callee_type->kind == TY_EXT_FUNCTION &&
                   i < callee_type->ext_function.params.len) {
            Type *param_type = callee_type->ext_function.params.data[i];
            Type *arg_type   = node->args.data[i]->type;
            arg = coerce_value(cg, arg, arg_type, param_type);
        }

        args.push_back(arg);
    }

    llvm::CallInst *call = cg.builder.CreateCall(callee_fn->getFunctionType(),
                                                   callee_fn, args);
    // Struct results come back by value; give them storage so the result is a pointer
    if (node->type && node->type->kind == TY_STRUCT)
        return spill_struct_value(cg, call, node->type, "call.result");
    return call;
}

static llvm::Value *gen_struct_decl(Codegen &cg, AstStructDecl *node) {
    // Build the LLVM struct type from field types
    std::vector<llvm::Type *> field_types;
    Type *struct_type = node->type; // annotated by typechecker

    for (size_t i = 0; i < struct_type->struct_.fields->len; i++) {
        Type *ft = struct_type->struct_.fields->data[i].type;
        // For struct fields that are themselves structs, use the concrete struct type
        if (ft->kind == TY_STRUCT) {
            field_types.push_back(get_llvm_struct_type(cg, ft));
        } else {
            field_types.push_back(llvm_type(cg, ft));
        }
    }

    std::string name(node->name.data, node->name.len);
    llvm::StructType *st = llvm::StructType::create(cg.ctx, field_types, name);
    cg.struct_types[name] = st;
    return nullptr;
}

static llvm::Value *gen_struct_literal(Codegen &cg, AstStructLiteral *node) {
    // The struct type must have been registered by gen_struct_decl
    std::string name(node->struct_name.data, node->struct_name.len);
    auto it = cg.struct_types.find(name);
    if (it == cg.struct_types.end()) {
        snprintf(cg.errbuf, sizeof(cg.errbuf),
                 "codegen: struct '%s' not registered", name.c_str());
        return nullptr;
    }
    llvm::StructType *st = it->second;

    // Allocate space for the struct on the stack
    llvm::Function *fn = cg.builder.GetInsertBlock()->getParent();
    llvm::AllocaInst *alloca = create_entry_alloca(cg, fn, st, (name + ".tmp").c_str());

    // Fill in each field in declaration order (node->type has the canonical field order)
    Type *struct_type = node->type;
    for (size_t i = 0; i < struct_type->struct_.fields->len; i++) {
        SV field_name = struct_type->struct_.fields->data[i].name;

        // Find the matching initialiser (may be in any order)
        Node *val_node = nullptr;
        for (size_t j = 0; j < node->fields.len; j++) {
            if (sv_eq(node->fields.data[j].name, field_name)) {
                val_node = node->fields.data[j].value;
                break;
            }
        }
        if (!val_node) {
            snprintf(cg.errbuf, sizeof(cg.errbuf),
                     "codegen: missing field in struct literal");
            return nullptr;
        }

        llvm::Value *val = gen_node(cg, val_node);
        if (!val) return nullptr;

        // GEP to the field pointer and store
        llvm::Value *field_ptr = cg.builder.CreateStructGEP(st, alloca, (unsigned)i);
        Type *ftype = struct_type->struct_.fields->data[i].type;

        // For nested struct fields: the value is a pointer to the struct in another alloca.
        // We must copy the bytes in rather than storing the pointer.
        if (ftype->kind == TY_STRUCT) {
            copy_struct(cg, field_ptr, val, ftype);
        } else {
            val = coerce_value(cg, val, val_node->type, ftype);
            cg.builder.CreateStore(val, field_ptr);
        }
    }

    return alloca; // return pointer to the struct
}

static llvm::Value *gen_field_access(Codegen &cg, AstFieldAccess *node) {
    // Generate the object (should return a pointer to the struct)
    llvm::Value *obj_ptr = gen_node(cg, node->object);
    if (!obj_ptr) return nullptr;

    // Get the struct type — auto-deref &T
    Type *obj_type = node->object->type;
    if (obj_type && obj_type->kind == TY_REF)
        obj_type = obj_type->ref.inner;

    if (!obj_type || obj_type->kind != TY_STRUCT) {
        snprintf(cg.errbuf, sizeof(cg.errbuf), "codegen: field access on non-struct");
        return nullptr;
    }

    std::string sname(obj_type->struct_.name.data, obj_type->struct_.name.len);
    auto it = cg.struct_types.find(sname);
    if (it == cg.struct_types.end()) {
        snprintf(cg.errbuf, sizeof(cg.errbuf),
                 "codegen: struct '%s' not registered", sname.c_str());
        return nullptr;
    }
    llvm::StructType *st = it->second;

    int idx = struct_field_index(obj_type, node->field);
    if (idx < 0) {
        snprintf(cg.errbuf, sizeof(cg.errbuf), "codegen: unknown struct field");
        return nullptr;
    }

    // GEP to the field and load its value
    llvm::Value *field_ptr = cg.builder.CreateStructGEP(st, obj_ptr, (unsigned)idx);
    Type *field_type = struct_field_type(obj_type, idx);
    llvm::Type *llvm_ft = llvm_type(cg, field_type);

    // For primitive fields, load the value; for struct fields, return the pointer
    if (field_type->kind == TY_STRUCT) {
        return field_ptr;
    }
    return cg.builder.CreateLoad(llvm_ft, field_ptr);
}

static llvm::Value *gen_while(Codegen &cg, AstWhile *node) {
    llvm::Function *fn = cg.builder.GetInsertBlock()->getParent();

    llvm::BasicBlock *header_bb = llvm::BasicBlock::Create(cg.ctx, "while.header", fn);
    llvm::BasicBlock *body_bb   = llvm::BasicBlock::Create(cg.ctx, "while.body");
    llvm::BasicBlock *exit_bb   = llvm::BasicBlock::Create(cg.ctx, "while.exit");

    // Push loop context so break/continue know where to jump
    cg.loop_stack.push_back({header_bb, exit_bb});

    // Fall into the header
    cg.builder.CreateBr(header_bb);

    // Header: evaluate condition
    cg.builder.SetInsertPoint(header_bb);
    llvm::Value *cond = gen_node(cg, node->cond);
    if (!cond) return nullptr;
    if (!cond->getType()->isIntegerTy(1)) {
        cond = cg.builder.CreateICmpNE(
            cond, llvm::Constant::getNullValue(cond->getType()), "while.cond");
    }
    cg.builder.CreateCondBr(cond, body_bb, exit_bb);

    // Body
    fn->insert(fn->end(), body_bb);
    cg.builder.SetInsertPoint(body_bb);
    gen_node(cg, node->body);
    // If body didn't terminate (no break/return), loop back to header
    if (!block_terminated(cg.builder.GetInsertBlock()))
        cg.builder.CreateBr(header_bb);

    // Exit
    fn->insert(fn->end(), exit_bb);
    cg.builder.SetInsertPoint(exit_bb);

    cg.loop_stack.pop_back();
    return nullptr;
}

static llvm::Value *gen_break(Codegen &cg, Node * /*node*/) {
    if (cg.loop_stack.empty()) {
        snprintf(cg.errbuf, sizeof(cg.errbuf), "codegen: break outside of loop");
        return nullptr;
    }
    cg.builder.CreateBr(cg.loop_stack.back().exit);
    return nullptr;
}

static llvm::Value *gen_continue(Codegen &cg, Node * /*node*/) {
    if (cg.loop_stack.empty()) {
        snprintf(cg.errbuf, sizeof(cg.errbuf), "codegen: continue outside of loop");
        return nullptr;
    }
    cg.builder.CreateBr(cg.loop_stack.back().header);
    return nullptr;
}

// ---------------------------------------------------------------------------
// Main dispatch
// ---------------------------------------------------------------------------

static llvm::Value *gen_node(Codegen &cg, Node *node) {
    static_assert(NK_COUNT == 25, "gen_node: NodeKind changed, update this switch");

    if (!node) return nullptr;

    switch (node->kind) {
        case NK_PROGRAM: {
            AstProgram *p = (AstProgram *)node;
            // Pass 1: register all struct types
            for (size_t i = 0; i < p->body.len; i++) {
                if (p->body.data[i]->kind == NK_STRUCT_DECL) {
                    gen_node(cg, p->body.data[i]);
                    if (cg.errbuf[0]) return nullptr;
                }
            }
            // Pass 2: forward-declare all functions (extern and Tyger) so that
            // forward calls work regardless of source order
            for (size_t i = 0; i < p->body.len; i++) {
                Node *stmt = p->body.data[i];
                if (stmt->kind == NK_EXTERN_FUNCTION_DECL) {
                    gen_node(cg, stmt);
                    if (cg.errbuf[0]) return nullptr;
                } else if (stmt->kind == NK_FUNCTION_DECL) {
                    // Declare the function signature only (no body yet)
                    AstFunctionDecl *fn = (AstFunctionDecl *)stmt;
                    llvm::FunctionType *ft = llvm_fn_type(cg, fn->type);
                    std::string fname(fn->name.data, fn->name.len);
                    if (!cg.mod.getFunction(fname))
                        llvm::Function::Create(ft, llvm::Function::ExternalLinkage,
                                               fname, cg.mod);
                }
            }
            // Pass 3: generate function bodies and everything else
            for (size_t i = 0; i < p->body.len; i++) {
                Node *stmt = p->body.data[i];
                if (stmt->kind != NK_STRUCT_DECL && stmt->kind != NK_EXTERN_FUNCTION_DECL) {
                    gen_node(cg, stmt);
                    if (cg.errbuf[0]) return nullptr;
                }
            }
            return nullptr;
        }
        case NK_EXTERN_FUNCTION_DECL: return gen_extern_function_decl(cg, (AstExternFunctionDecl *)node);
        case NK_FUNCTION_DECL:        return gen_function_decl(cg, (AstFunctionDecl *)node);
        case NK_VAR_DECL:             return gen_var_decl(cg, (AstVarDecl *)node);
        case NK_BLOCK:                return gen_block(cg, (AstBlock *)node);
        case NK_RETURN:               return gen_return(cg, (AstReturn *)node);
        case NK_IF:                   return gen_if(cg, (AstIf *)node);
        case NK_WHILE:                return gen_while(cg, (AstWhile *)node);
        case NK_BREAK:                return gen_break(cg, node);
        case NK_CONTINUE:             return gen_continue(cg, node);
        case NK_STRUCT_DECL:          return gen_struct_decl(cg, (AstStructDecl *)node);
        case NK_STRUCT_LITERAL:       return gen_struct_literal(cg, (AstStructLiteral *)node);
        case NK_FIELD_ACCESS:         return gen_field_access(cg, (AstFieldAccess *)node);
        case NK_IDENTIFIER:           return gen_identifier(cg, (AstIdentifier *)node);
        case NK_NUMERIC_LITERAL:      return gen_numeric_literal(cg, (AstNumericLiteral *)node);
        case NK_STRING_LITERAL:       return gen_string_literal(cg, (AstStringLiteral *)node);
        case NK_BOOLEAN_LITERAL:      return gen_boolean_literal(cg, (AstBooleanLiteral *)node);
        case NK_NONE_LITERAL:         return gen_none_literal(cg, node);
        case NK_BINARY_EXPR:          return gen_binary_expr(cg, (AstBinaryExpr *)node);
        case NK_ASSIGNMENT_EXPR:      return gen_assignment_expr(cg, (AstAssignmentExpr *)node);
        case NK_CALL_EXPR:            return gen_call_expr(cg, (AstCallExpr *)node);
        case NK_UNWRAP_EXPR:          return gen_unwrap_expr(cg, (AstUnwrapExpr *)node);
        case NK_ADDR_OF:              return gen_addr_of(cg, (AstAddrOf *)node);
        case NK_ALLOC_EXPR:           return gen_alloc_expr(cg, (AstAllocExpr *)node);
        case NK_FREE_STMT:            return gen_free_stmt(cg, (AstFreeStmt *)node);
        case NK_COUNT:                break;
    }

    snprintf(cg.errbuf, sizeof(cg.errbuf),
             "codegen: unhandled node kind %d", (int)node->kind);
    return nullptr;
}

// ---------------------------------------------------------------------------
// Public entry point
// ---------------------------------------------------------------------------

CodegenResult codegen(AstProgram *program, const char *out_path, Arena *arena) {
    CodegenResult result;
    result.error = nullptr;

    Codegen cg("tyger_module", arena);

    // Let clang determine the target triple when compiling the .ll file.
    // Embedding a triple here causes version mismatch warnings on newer OS.

    gen_node(cg, (Node *)program);

    if (cg.errbuf[0]) {
        result.error = arena_copy_str(arena, cg.errbuf, strlen(cg.errbuf));
        return result;
    }

    // Verify the module
    std::string verify_err;
    llvm::raw_string_ostream verify_os(verify_err);
    if (llvm::verifyModule(cg.mod, &verify_os)) {
        verify_os.flush();
        result.error = arena_copy_str(arena, verify_err.c_str(), verify_err.size());
        return result;
    }

    // Write IR to file
    std::error_code ec;
    llvm::raw_fd_ostream out(out_path, ec, llvm::sys::fs::OF_Text);
    if (ec) {
        std::string msg = "cannot open output file: " + ec.message();
        result.error = arena_copy_str(arena, msg.c_str(), msg.size());
        return result;
    }
    cg.mod.print(out, nullptr);

    return result;
}
