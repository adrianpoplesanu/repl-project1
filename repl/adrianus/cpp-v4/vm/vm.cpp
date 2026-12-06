#include "vm.h"
#include "vm_context.h"
#include "code.h"
#include "objects.h"
#include "utils.h"
#include "compiler.h"
#include "../parser.h"
#include "../ast.h"
#include "../builtins_registry.h"
#include "../evaluator.h"
#include "../hashpair.h"
#include "../utils.h"
#include "../socket_utils.h"
#include "../thread_utils.h"
#include "../environment.h"
#include "../builtins_registry_names.h"
#include "../task_scheduler.h"
#include <iostream>
#include <vector>
#include <functional>
#include <cstdint>
#include <unordered_map>
#include <climits>
#include <algorithm>
#include <cmath>
#include <future>
#include <thread>
#include <memory>

extern Ad_Object* locals_builtin(std::vector<Ad_Object*> args, Environment* env, GarbageCollector* gc);

static thread_local bool g_vm_disable_async_spawn = false;

static std::string vm_property_field_name(Ad_Object* field_name_obj);

static void vm_track(GarbageCollector* gc, Ad_Object* obj) {
    if (gc != nullptr && obj != nullptr) {
        gc->addObject(obj);
    }
}

static AdClosureObject* lookup_class_method(AdCompiledClass* klass, const std::string& name) {
    if (klass == nullptr) {
        return nullptr;
    }
    auto it = klass->methods.find(name);
    if (it != klass->methods.end() && it->second != nullptr) {
        return it->second;
    }
    for (AdCompiledClass* super : klass->supers) {
        AdClosureObject* method = lookup_class_method(super, name);
        if (method != nullptr) {
            return method;
        }
    }
    return nullptr;
}

static int instruction_width_at_ip(const Instructions& ins, int offset) {
    if (offset < 0 || offset >= ins.size) {
        return 0;
    }
    Definition* def = lookup(ins.bytes[static_cast<size_t>(offset)]);
    if (def == nullptr) {
        return 1;
    }
    int width = 1;
    for (int j = 0; j < def->size; ++j) {
        width += def->operandWidths[j];
    }
    return width;
}

static void rebase_uint16_operand(Instructions& ins, int operand_ip, int offset) {
    if (operand_ip + 1 >= ins.size) {
        return;
    }
    int idx = read_uint16(ins, operand_ip);
    idx += offset;
    ins.bytes[static_cast<size_t>(operand_ip)] = static_cast<unsigned char>((idx >> 8) & 0xFF);
    ins.bytes[static_cast<size_t>(operand_ip + 1)] = static_cast<unsigned char>(idx & 0xFF);
}

static void rebase_instruction_constants(Instructions& ins, int offset) {
    if (offset == 0) {
        return;
    }
    int i = 0;
    while (i < ins.size) {
        unsigned char op = ins.bytes[static_cast<size_t>(i)];
        if (op == static_cast<unsigned char>(OP_CONSTANT) ||
            op == static_cast<unsigned char>(OP_CLOSURE)) {
            rebase_uint16_operand(ins, i + 1, offset);
        }
        int w = instruction_width_at_ip(ins, i);
        if (w <= 0) {
            break;
        }
        i += w;
    }
}

static void rebase_compiled_function_constants(AdCompiledFunction* fn, int offset);
static void rebase_object_constants(Ad_Object* obj, int offset);

static void rebase_compiled_function_constants(AdCompiledFunction* fn, int offset) {
    if (fn == nullptr || offset == 0) {
        return;
    }
    if (fn->instructions != nullptr) {
        rebase_instruction_constants(*fn->instructions, offset);
    }
    for (Ad_Object* default_value : fn->default_arg_values) {
        rebase_object_constants(default_value, offset);
    }
}

static void rebase_object_constants(Ad_Object* obj, int offset) {
    if (obj == nullptr || offset == 0) {
        return;
    }
    switch (obj->Type()) {
        case OBJ_COMPILED_FUNCTION:
            rebase_compiled_function_constants(static_cast<AdCompiledFunction*>(obj), offset);
            break;
        case OBJ_CLOSURE: {
            auto* closure = static_cast<AdClosureObject*>(obj);
            rebase_compiled_function_constants(closure->fn, offset);
            break;
        }
        case OBJ_COMPILED_CLASS: {
            auto* klass = static_cast<AdCompiledClass*>(obj);
            for (AdCompiledFunction* initializer : klass->field_initializers) {
                rebase_compiled_function_constants(initializer, offset);
            }
            for (const auto& entry : klass->methods) {
                rebase_object_constants(entry.second, offset);
            }
            for (AdCompiledClass* super : klass->supers) {
                rebase_object_constants(super, offset);
            }
            break;
        }
        default:
            break;
    }
}

namespace {

bool is_nullish(Ad_Object* obj) {
    return obj == nullptr || obj == &NULLOBJECT || obj->Type() == OBJ_NULL;
}

int int_value(Ad_Object* obj) {
    return static_cast<Ad_Integer_Object*>(obj)->value;
}

Ad_Object* vm_new_sub_list(Ad_Object* target, int i1, int i2, int step, GarbageCollector* gc) {
    std::vector<Ad_Object*> elements;
    int max = static_cast<int>(static_cast<Ad_List_Object*>(target)->elements.size());

    if (step < 0 && i1 < -max) {
        auto* empty = new Ad_List_Object();
        vm_track(gc, empty);
        return empty;
    }
    if (step < 0 && i1 >= max) {
        i1 = INT_MAX;
    }
    if (step < 0 && i2 < -max) {
        i2 = -INT_MAX;
    }

    if (i1 == INT_MAX) {
        i1 = max - 1;
    } else {
        if (i1 < -max) i1 = -max;
        if (i1 < 0) i1 += max;
        if (i1 > max) i1 = max;
    }

    if (i2 == -INT_MAX) {
        i2 = -1;
    } else {
        if (i2 < -max) i2 = -max;
        if (i2 < 0) i2 += max;
        if (i2 > max) i2 = max;
    }

    if (step > 0) {
        for (int i = i1; i < i2; i += step) {
            elements.push_back(static_cast<Ad_List_Object*>(target)->elements.at(static_cast<size_t>(i))->copy(gc));
        }
    } else if (step < 0) {
        for (int i = i1; i > i2; i += step) {
            elements.push_back(static_cast<Ad_List_Object*>(target)->elements.at(static_cast<size_t>(i))->copy(gc));
        }
    }
    auto* result = new Ad_List_Object(elements);
    if (gc != nullptr) {
        gc->addObject(result);
    }
    return result;
}

Ad_Object* vm_new_sub_string(Ad_Object* target, int i1, int i2, int step, GarbageCollector* gc) {
    std::string original = static_cast<Ad_String_Object*>(target)->value;
    std::string result;

    if (i1 < 0 && i2 < 0 && step > 0) {
        i1 += static_cast<int>(original.length());
        i2 += static_cast<int>(original.length());
    } else if (i1 < 0 && i2 < 0 && step < 0) {
        i1 += static_cast<int>(original.length());
        if (i2 < -static_cast<int>(original.length())) {
            i2 = -1;
        } else {
            i2 += static_cast<int>(original.length());
        }
    } else if (i1 < 0 && i2 == static_cast<int>(original.length()) && step < 0) {
        if (i1 < -static_cast<int>(original.length())) {
            auto* empty = new Ad_String_Object("");
            vm_track(gc, empty);
            return empty;
        }
        i1 += static_cast<int>(original.length());
        i2 = -1;
    } else if (i1 < 0 && i2 > 0) {
        i1 += static_cast<int>(original.length());
    } else if (i1 > 0 && i2 < 0 && step < 0) {
        i2 += static_cast<int>(original.length());
    } else if (i1 >= 0 && i2 < 0 && step > 0) {
        i2 += static_cast<int>(original.length());
    } else if (i1 < 0 && i2 >= 0 && step < 0) {
        i1 += static_cast<int>(original.length());
    } else if (i1 == 0 && i2 > 0 && step < 0) {
        i1 += static_cast<int>(original.length()) - 1;
        if (i2 == static_cast<int>(original.length()) - 1) {
            i2 = -1;
        }
    }

    if (i1 < i2 && step > 0) {
        for (int i = i1; i < i2; i += step) {
            result += original.at(static_cast<size_t>(i));
        }
    } else if (i1 > i2 && step < 0) {
        for (int i = i1; i > i2; i += step) {
            result += original.at(static_cast<size_t>(i));
        }
    } else if (i1 < i2 && step < 0) {
        for (int i = i2; i >= i1; i += step) {
            result += original.at(static_cast<size_t>(i));
        }
    }

    auto* out = new Ad_String_Object(result);
    if (gc != nullptr) {
        gc->addObject(out);
    }
    return out;
}

bool vm_objects_equal(Ad_Object* left, Ad_Object* right) {
    if (left == right) {
        return true;
    }
    if (left == nullptr || right == nullptr) {
        return false;
    }
    if (left->Type() != right->Type()) {
        return false;
    }
    switch (left->Type()) {
        case OBJ_NULL:
            return true;
        case OBJ_BOOL:
            return static_cast<Ad_Boolean_Object*>(left)->value ==
                   static_cast<Ad_Boolean_Object*>(right)->value;
        case OBJ_INT:
            return static_cast<Ad_Integer_Object*>(left)->value ==
                   static_cast<Ad_Integer_Object*>(right)->value;
        case OBJ_FLOAT:
            return static_cast<Ad_Float_Object*>(left)->value ==
                   static_cast<Ad_Float_Object*>(right)->value;
        case OBJ_STRING:
            return static_cast<Ad_String_Object*>(left)->value ==
                   static_cast<Ad_String_Object*>(right)->value;
        case OBJ_HASH: {
            const auto& left_pairs = static_cast<Ad_Hash_Object*>(left)->pairs;
            const auto& right_pairs = static_cast<Ad_Hash_Object*>(right)->pairs;
            if (left_pairs.size() != right_pairs.size()) {
                return false;
            }
            for (const auto& entry : left_pairs) {
                auto right_it = right_pairs.find(entry.first);
                if (right_it == right_pairs.end()) {
                    return false;
                }
                if (!vm_objects_equal(entry.second.key, right_it->second.key)) {
                    return false;
                }
                if (!vm_objects_equal(entry.second.value, right_it->second.value)) {
                    return false;
                }
            }
            return true;
        }
        case OBJ_LIST: {
            const auto& left_elems = static_cast<Ad_List_Object*>(left)->elements;
            const auto& right_elems = static_cast<Ad_List_Object*>(right)->elements;
            if (left_elems.size() != right_elems.size()) {
                return false;
            }
            for (size_t i = 0; i < left_elems.size(); ++i) {
                if (!vm_objects_equal(left_elems[i], right_elems[i])) {
                    return false;
                }
            }
            return true;
        }
        default:
            return false;
    }
}

static bool vm_frame_is_class_method(Frame* frame) {
    return frame != nullptr && frame->cl != nullptr && frame->cl->fn != nullptr &&
           frame->cl->fn->is_class_method;
}

} // namespace

VM::VM() {
    sp = 0;
    gc = nullptr;
    frames.clear();
    frames_index = 0;
    constants.clear();
    globals.clear();
    global_names.clear();
    has_loaded_bytecode = false;
    warn_return_outside_function = true;
    for (int i = 0; i < stackSize; ++i) {
        stack[i] = nullptr;
    }
}

void VM::load(Bytecode bytecode) {
    last_loaded_bytecode = bytecode;
    has_loaded_bytecode = true;

    // Store constants from bytecode
    constants = bytecode.constants;
    global_names = bytecode.global_names;
    bootstrap_global_names = bytecode.bootstrap_global_names;
    globals.clear();
    
    // Create an AdCompiledFunction with the instructions
    AdCompiledFunction* compiledFn = new AdCompiledFunction();
    Instructions* instructions = new Instructions();
    instructions->bytes = bytecode.instructions.bytes;
    instructions->size = bytecode.instructions.size;
    compiledFn->instructions = instructions;
    compiledFn->num_locals = bytecode.main_locals;
    compiledFn->local_names = bytecode.main_local_names;
    
    // Create an AdClosureObject wrapping the compiled function
    AdClosureObject* closure = new AdClosureObject();
    closure->fn = compiledFn;
    vm_track(gc, closure);

    // Create the initial frame with the closure. Script locals occupy the bottom of the stack.
    frames.clear();
    frames_index = 0;
    sp = 0;
    Frame frame(closure, -1, 0, nullptr);
    push_frame(frame);
    int locals = bytecode.main_locals;
    if (locals < 0) {
        locals = 0;
    }
    if (locals > stackSize) {
        locals = stackSize;
    }
    for (int i = 0; i < locals; ++i) {
        stack[i] = nullptr;
    }
    sp = locals;
}

void VM::printLogs() {
    if (!has_loaded_bytecode) {
        return;
    }
    write_bytecode_log(last_loaded_bytecode);
}

void VM::maybe_garbage_collect() {
    if (gc == nullptr || !gc->vmMidRunCollection) {
        return;
    }
    if (!gc->collectionDue()) {
        return;
    }
    gc->markObjectsVM(this);
    gc->sweepObjectsVM();
    gc->noteCollected();
}

bool VM::execute_instruction() {
    if (frames_index <= 0) {
        return false;
    }
    const bool ok = dispatch_loop(frames_index - 1, 0, true);
    return ok && frames_index > 0;
}

bool VM::dispatch_loop(int stop_frames, uint64_t max_instructions, bool single_step) {
    if (frames_index <= stop_frames) {
        return false;
    }
    Frame* frame = &frames[static_cast<size_t>(frames_index - 1)];
    Instructions* ins = frame->instructions();
    int code_n = static_cast<int>(ins->bytes.size());
    int ip = frame->ip;
    int lsp = sp;
    int base = frame->base_pointer;
    uint64_t executed = 0;
    bool stop_vm = false;

    while (frames_index > stop_frames) {
        if (ip >= code_n - 1) {
            break;
        }
        if (max_instructions != 0 && ++executed > max_instructions) {
            std::cerr << "[ VM Error ] instruction budget exceeded (set AD_VM_MAX_INSTRUCTIONS to raise the cap)\n";
            break;
        }
        ip += 1;
        if (ip < 0 || ip >= code_n) {
            break;
        }
        const OpCodeType opcode = static_cast<OpCodeType>(ins->bytes[static_cast<size_t>(ip)]);
        const bool pre_cold =
            opcode != OP_CONSTANT && opcode != OP_ADD && opcode != OP_SUB && opcode != OP_MULTIPLY &&
            opcode != OP_DIVIDE && opcode != OP_MOD && opcode != OP_ADD_INT && opcode != OP_POP &&
            opcode != OP_TRUE && opcode != OP_FALSE && opcode != OP_JUMP && opcode != OP_JUMP_NOT_TRUTHY &&
            opcode != OP_NULL && opcode != OP_SET_GLOBAL && opcode != OP_GET_GLOBAL && opcode != OP_SET_LOCAL &&
            opcode != OP_GET_LOCAL && opcode != OP_INC_LOCAL && opcode != OP_CMP_JUMP;
        bool cold = pre_cold;
        if (pre_cold) {
            sp = lsp;
            frame->ip = ip;
        }

        auto int_binop = [](OpCodeType op, int left_val, int right_val, int* out) -> bool {
            switch (op) {
                case OP_ADD:
                case OP_ADD_INT:
                    *out = left_val + right_val;
                    return true;
                case OP_SUB:
                    *out = left_val - right_val;
                    return true;
                case OP_MULTIPLY:
                    *out = left_val * right_val;
                    return true;
                case OP_DIVIDE:
                    if (right_val == 0) {
                        return false;
                    }
                    *out = left_val / right_val;
                    return true;
                case OP_MOD:
                    if (right_val == 0) {
                        return false;
                    }
                    *out = left_val % right_val;
                    return true;
                default:
                    return false;
            }
        };

    switch (opcode) {
    case OP_CONSTANT: {
        const int const_index = (ins->bytes[static_cast<size_t>(ip + 1)] << 8) |
                                ins->bytes[static_cast<size_t>(ip + 2)];
        ip += 2;
        if (const_index >= 0 && const_index < static_cast<int>(constants.size()) && lsp < stackSize) {
            stack[lsp++] = constants[static_cast<size_t>(const_index)];
        }
        break;
    }
    case OP_ADD:
    case OP_SUB:
    case OP_MULTIPLY:
    case OP_DIVIDE:
    case OP_MOD:
    case OP_ADD_INT: {
        if (lsp >= 2) {
            Ad_Object* right = stack[lsp - 1];
            Ad_Object* left = stack[lsp - 2];
            if (left != nullptr && right != nullptr && left->type == OBJ_INT && right->type == OBJ_INT) {
                int result = 0;
                if (int_binop(opcode, static_cast<Ad_Integer_Object*>(left)->value,
                              static_cast<Ad_Integer_Object*>(right)->value, &result)) {
                    lsp -= 2;
                    if (lsp < stackSize) {
                        stack[lsp++] = ad_make_integer(gc, result);
                    }
                    break;
                }
            }
        }
        sp = lsp;
        frame->ip = ip;
        execute_binary_operation(opcode == OP_ADD_INT ? OP_ADD : opcode);
        cold = true;
        break;
    }
    case OP_EQUAL:
    case OP_NOTEQUAL:
    case OP_GREATERTHAN:
    case OP_GREATERTHAN_EQUAL: {
        execute_comparison(opcode);
        break;
    }
    case OP_AND:
    case OP_OR: {
        if (sp < 2) {
            std::cerr << "[ VM Error ] Not enough elements on stack for boolean op\n";
            return false;
        }
        Ad_Object* right = pop();
        Ad_Object* left = pop();
        if (left == nullptr || right == nullptr || left->Type() != OBJ_BOOL || right->Type() != OBJ_BOOL) {
            std::cerr << "[ VM Error ] Unsupported types for boolean op\n";
            push(&NULLOBJECT);
        } else {
            bool lv = static_cast<Ad_Boolean_Object*>(left)->value;
            bool rv = static_cast<Ad_Boolean_Object*>(right)->value;
            push(native_bool_to_boolean_object(opcode == OP_AND ? (lv && rv) : (lv || rv)));
        }
        break;
    }
    case OP_BANG: {
        execute_bang_operator();
        break;
    }
    case OP_MINUS: {
        execute_minus_operator();
        break;
    }
    case OP_POP: {
        if (lsp > 0) {
            --lsp;
        }
        break;
    }
    case OP_FILE_STMT_OUTPUT: {
        if (sp <= 0) {
            std::cerr << "[ VM Error ] OP_FILE_STMT_OUTPUT: stack underflow\n";
        } else {
            Ad_Object* result = pop();
            if (result != nullptr && result->Type() != OBJ_SIGNAL) {
                std::cout << result->Inspect() << '\n';
                std::cout.flush();
                if (result->Type() == OBJ_ERROR) {
                    return false;
                }
            }
        }
        break;
    }
    case OP_TRUE: {
        if (lsp < stackSize) {
            stack[lsp++] = &TRUE;
        }
        break;
    }
    case OP_FALSE: {
        if (lsp < stackSize) {
            stack[lsp++] = &FALSE;
        }
        break;
    }
    case OP_JUMP: {
        sp = lsp;
        frame->ip = ip;
        maybe_garbage_collect();
        lsp = sp;
        const int pos = (ins->bytes[static_cast<size_t>(ip + 1)] << 8) | ins->bytes[static_cast<size_t>(ip + 2)];
        ip = pos - 1;
        break;
    }
    case OP_JUMP_NOT_TRUTHY: {
        sp = lsp;
        frame->ip = ip;
        maybe_garbage_collect();
        lsp = sp;
        const int pos = (ins->bytes[static_cast<size_t>(ip + 1)] << 8) | ins->bytes[static_cast<size_t>(ip + 2)];
        ip += 2;
        Ad_Object* condition = lsp > 0 ? stack[--lsp] : nullptr;
        if (!is_truthy(condition)) {
            ip = pos - 1;
        }
        break;
    }
    case OP_CMP_JUMP: {
        sp = lsp;
        frame->ip = ip;
        maybe_garbage_collect();
        lsp = sp;
        const int pos = (ins->bytes[static_cast<size_t>(ip + 1)] << 8) | ins->bytes[static_cast<size_t>(ip + 2)];
        const int kind = ins->bytes[static_cast<size_t>(ip + 3)];
        ip += 3;
        if (lsp < 2) {
            std::cerr << "[ VM Error ] OP_CMP_JUMP: stack underflow\n";
            stop_vm = true;
            break;
        }
        Ad_Object* right = stack[--lsp];
        Ad_Object* left = stack[--lsp];
        bool holds = false;
        if (left != nullptr && right != nullptr && left->type == OBJ_INT && right->type == OBJ_INT) {
            const int lv = static_cast<Ad_Integer_Object*>(left)->value;
            const int rv = static_cast<Ad_Integer_Object*>(right)->value;
            holds = kind == 0 ? (lv > rv) : (lv >= rv);
        } else {
            stack[lsp++] = left;
            stack[lsp++] = right;
            sp = lsp;
            frame->ip = ip;
            execute_comparison(kind == 0 ? OP_GREATERTHAN : OP_GREATERTHAN_EQUAL);
            lsp = sp;
            Ad_Object* condition = lsp > 0 ? stack[--lsp] : nullptr;
            holds = is_truthy(condition);
        }
        if (!holds) {
            ip = pos - 1;
        }
        break;
    }
    case OP_NULL: {
        if (lsp < stackSize) {
            stack[lsp++] = &NULLOBJECT;
        }
        break;
    }
    case OP_SET_GLOBAL: {
        const int global_index = (ins->bytes[static_cast<size_t>(ip + 1)] << 8) |
                                 ins->bytes[static_cast<size_t>(ip + 2)];
        ip += 2;
        if (global_index >= static_cast<int>(globals.size())) {
            globals.resize(static_cast<size_t>(global_index + 1), nullptr);
        }
        Ad_Object* value = lsp > 0 ? stack[--lsp] : nullptr;
        if (value != nullptr && value->type == OBJ_ERROR) {
            std::cout << value->Inspect() << "\n";
            sp = lsp;
            frame->ip = ip;
            stop_vm = true;
            break;
        }
        globals[static_cast<size_t>(global_index)] = value;
        break;
    }
    case OP_GET_GLOBAL: {
        const int global_index = (ins->bytes[static_cast<size_t>(ip + 1)] << 8) |
                                 ins->bytes[static_cast<size_t>(ip + 2)];
        ip += 2;
        Ad_Object* value = nullptr;
        if (global_index >= 0 && global_index < static_cast<int>(globals.size())) {
            value = globals[static_cast<size_t>(global_index)];
        }
        if (value != nullptr) {
            if (lsp < stackSize) {
                stack[lsp++] = value;
            }
        } else {
            sp = lsp;
            frame->ip = ip;
            cold = true;
            std::string var_name = "unknown";
            if (global_index >= 0 && global_index < static_cast<int>(global_names.size()) &&
                !global_names[static_cast<size_t>(global_index)].empty()) {
                var_name = global_names[static_cast<size_t>(global_index)];
            }
            AdCompiledInstance* inst = nullptr;
            if (vm_frame_is_class_method(frame)) {
                inst = frame->bound_instance;
                if (inst == nullptr && frame->cl != nullptr) {
                    inst = frame->cl->bound_owner;
                }
            }
            if (inst != nullptr) {
                const int field_index = lookup_instance_field_index(inst, var_name);
                if (field_index >= 0 && field_index < static_cast<int>(inst->fields.size())) {
                    Ad_Object* field_value = inst->fields[static_cast<size_t>(field_index)];
                    if (field_value != nullptr) {
                        push(field_value);
                        break;
                    }
                }
            }
            auto* err = new Ad_Error_Object("variable " + var_name + " undefined.");
            if (gc != nullptr) {
                gc->addObject(err);
            }
            push(err);
        }
        break;
    }
    case OP_SET_LOCAL: {
        const int local_index = ins->bytes[static_cast<size_t>(ip + 1)];
        ip += 1;
        const int slot = base + local_index;
        if (slot < 0 || slot >= stackSize) {
            std::cerr << "[ VM Error ] OP_SET_LOCAL: local slot out of bounds: " << slot << std::endl;
            break;
        }
        Ad_Object* value = lsp > 0 ? stack[--lsp] : nullptr;
        if (value != nullptr && value->type == OBJ_ERROR) {
            std::cout << value->Inspect() << "\n";
            sp = lsp;
            frame->ip = ip;
            stop_vm = true;
            break;
        }
        stack[slot] = value;
        break;
    }
    case OP_GET_LOCAL: {
        const int local_index = ins->bytes[static_cast<size_t>(ip + 1)];
        ip += 1;
        const int slot = base + local_index;
        if (slot < 0 || slot >= stackSize) {
            std::cerr << "[ VM Error ] OP_GET_LOCAL: local slot out of bounds: " << slot << std::endl;
            break;
        }
        Ad_Object* value = stack[slot];
        if (value == nullptr) {
            std::string var_name = "unknown";
            if (frame->cl != nullptr && frame->cl->fn != nullptr) {
                for (const auto& entry : frame->cl->fn->local_names) {
                    if (entry.second == local_index) {
                        var_name = entry.first;
                        break;
                    }
                }
            }
            auto* err = new Ad_Error_Object("variable " + var_name + " undefined.");
            if (gc != nullptr) {
                gc->addObject(err);
            }
            value = err;
        }
        if (lsp < stackSize) {
            stack[lsp++] = value;
        }
        break;
    }
    case OP_INC_LOCAL: {
        const int local_index = ins->bytes[static_cast<size_t>(ip + 1)];
        ip += 1;
        const int slot = base + local_index;
        if (slot < 0 || slot >= stackSize) {
            std::cerr << "[ VM Error ] OP_INC_LOCAL: local slot out of bounds: " << slot << std::endl;
            break;
        }
        Ad_Object* current = stack[slot];
        if (current != nullptr && current->type == OBJ_INT) {
            stack[slot] = ad_make_integer(gc, static_cast<Ad_Integer_Object*>(current)->value + 1);
        } else {
            sp = lsp;
            frame->ip = ip;
            if (lsp < stackSize) {
                stack[lsp++] = current;
            }
            sp = lsp;
            if (lsp < stackSize) {
                stack[lsp++] = ad_make_integer(gc, 1);
            }
            sp = lsp;
            execute_binary_operation(OP_ADD);
            lsp = sp;
            if (lsp > 0) {
                stack[slot] = stack[--lsp];
            }
            cold = true;
        }
        break;
    }
    case OP_GET_BUILTIN: {
        int builtin_index = read_uint8(*ins, ip + 1);
        frame->ip += 1;
        Ad_Object* builtin_obj = vm_get_builtin_object(builtin_index);
        if (builtin_obj != nullptr) {
            push(builtin_obj);
        } else {
            std::cerr << "[ VM Error ] OP_GET_BUILTIN: invalid index " << builtin_index << std::endl;
        }
        break;
    }
    case OP_ARRAY: {
        int numElements = read_uint16(*ins, ip + 1);
        frame->ip += 2;
        Ad_Object* array_obj = build_array(sp - numElements, sp);
        sp = sp - numElements;
        push(array_obj);
        break;
    }
    case OP_HASH: {
        int numElements = read_uint16(*ins, ip + 1);
        frame->ip += 2;
        Ad_Object* hash_obj = build_hash(sp - numElements, sp);
        sp = sp - numElements;
        push(hash_obj);
        break;
    }
    case OP_INDEX: {
        Ad_Object* index = pop();
        Ad_Object* left = pop();
        execute_index_expression(left, index);
        break;
    }
    case OP_SET_INDEX: {
        Ad_Object* value = pop();
        Ad_Object* index = pop();
        Ad_Object* left = pop();
        execute_set_index_expression(left, index, value);
        break;
    }
    case OP_POSTFIX_INDEX: {
        if (sp < 4) {
            std::cerr << "[ VM Error ] OP_POSTFIX_INDEX: stack underflow\n";
        } else {
            Ad_Object* index = pop();
            Ad_Object* left = pop();
            Ad_Object* new_value = pop();
            Ad_Object* old_value = pop();
            execute_set_index_expression(left, index, new_value);
            push(old_value != nullptr ? old_value : &NULLOBJECT);
        }
        break;
    }
    case OP_SLICE: {
        if (sp < 4) {
            std::cerr << "[ VM Error ] OP_SLICE: stack underflow\n";
        } else {
            Ad_Object* step = pop();
            Ad_Object* end = pop();
            Ad_Object* start = pop();
            Ad_Object* left = pop();
            execute_slice_expression(left, start, end, step);
        }
        break;
    }
    case OP_PATCH_INDEX: {
        if (sp < 3) {
            std::cerr << "[ VM Error ] OP_PATCH_INDEX: stack underflow\n";
        } else {
            Ad_Object* index = pop();
            Ad_Object* left = pop();
            Ad_Object* value = pop();
            execute_set_index_expression(left, index, value);
        }
        break;
    }
    case OP_CLOSURE: {
        int const_index = read_uint16(*ins, ip + 1);
        int num_free = read_uint8(*ins, ip + 3);
        frame->ip += 3;
        if (const_index < 0 || const_index >= static_cast<int>(constants.size()) ||
            constants[const_index] == nullptr ||
            constants[const_index]->Type() != OBJ_COMPILED_FUNCTION) {
            std::cerr << "[ VM Error ] OP_CLOSURE invalid compiled function constant\n";
        } else {
            auto* closure = new AdClosureObject();
            closure->fn = static_cast<AdCompiledFunction*>(constants[const_index]);
            closure->owns_fn = false;
            closure->free_vars.resize(static_cast<size_t>(num_free));
            for (int i = num_free - 1; i >= 0; --i) {
                closure->free_vars[static_cast<size_t>(i)] = pop();
            }
            vm_track(gc, closure);
            push(closure);
        }
        break;
    }
    case OP_GET_FREE: {
        int free_index = read_uint8(*ins, ip + 1);
        frame->ip += 1;
        if (frame->cl == nullptr || free_index < 0 ||
            free_index >= static_cast<int>(frame->cl->free_vars.size())) {
            std::cerr << "[ VM Error ] OP_GET_FREE: index out of bounds\n";
        } else {
            Ad_Object* captured = frame->cl->free_vars[static_cast<size_t>(free_index)];
            push(captured != nullptr ? captured : &NULLOBJECT);
        }
        break;
    }
    case OP_CURRENT_CLOSURE: {
        if (frame->cl == nullptr) {
            std::cerr << "[ VM Error ] OP_CURRENT_CLOSURE: no active closure\n";
        } else {
            push(frame->cl);
        }
        break;
    }
    case OP_CALL: {
        maybe_garbage_collect();
        int num_args = read_uint8(*ins, ip + 1);
        frame->ip += 1;
        execute_call(num_args);
        break;
    }
    case OP_SPAWN: {
        maybe_garbage_collect();
        int num_args = read_uint8(*ins, ip + 1);
        frame->ip += 1;
        execute_spawn(num_args);
        break;
    }
    case OP_AWAIT: {
        execute_await();
        break;
    }
    case OP_CALL_KW: {
        maybe_garbage_collect();
        int num_pos = read_uint8(*ins, ip + 1);
        int num_kw = read_uint8(*ins, ip + 2);
        frame->ip += 2;
        execute_call_kw(num_pos, num_kw);
        break;
    }
    case OP_RETURN_VALUE: {
        Ad_Object* return_value = pop();
        const bool returning_from_main = frames_index == 1;
        Frame ret_frame = pop_frame();
        sp = ret_frame.base_pointer - 1;
        if (sp < 0) {
            sp = 0;
        }
        if (returning_from_main && warn_return_outside_function) {
            std::cout << "WARNING: return outside function\n";
        }
        push(return_value);
        if (frames_index == 0) {
            return false;
        }
        break;
    }
    case OP_RETURN: {
        Frame ret_frame = pop_frame();
        sp = ret_frame.base_pointer - 1;
        if (sp < 0) {
            sp = 0;
        }
        push(nullptr);
        if (frames_index == 0) {
            return false;
        }
        break;
    }
    case OP_CLASS: {
        auto* klass = new AdCompiledClass();
        vm_track(gc, klass);
        push(klass);
        break;
    }
    case OP_SET_METHOD: {
        execute_set_method();
        break;
    }
    case OP_GET_PROPERTY_SYM: {
        int sym_index = read_uint16(*ins, ip + 1);
        frame->ip += 2;
        execute_get_property_sym(sym_index);
        break;
    }
    case OP_PATCH_PROPERTY_SYM: {
        int sym_index = read_uint16(*ins, ip + 1);
        frame->ip += 2;
        execute_patch_property_sym(sym_index);
        break;
    }
    case OP_GET_PROPERTY: {
        execute_get_property();
        break;
    }
    case OP_SET_PROPERTY: {
        execute_set_property();
        break;
    }
    case OP_GET_METHOD: {
        execute_get_method();
        break;
    }
    case OP_GET_THIS: {
        execute_get_this();
        break;
    }
    case OP_GET_SUPER_METHOD: {
        execute_get_super_method();
        break;
    }
    default: {
        std::cerr << "[ VM Error ] unknown opcode: " << static_cast<int>(opcode) << std::endl;
        break;
    }
    }

        if (stop_vm) {
            if (!cold) {
                frame->ip = ip;
                sp = lsp;
            }
            break;
        }
        if (cold) {
            if (frames_index <= 0) {
                stop_vm = true;
                break;
            }
            frame = &frames[static_cast<size_t>(frames_index - 1)];
            ins = frame->instructions();
            code_n = static_cast<int>(ins->bytes.size());
            ip = frame->ip;
            lsp = sp;
            base = frame->base_pointer;
        }
        if (single_step) {
            break;
        }
    }

    if (!stop_vm && frames_index > 0) {
        frame->ip = ip;
        sp = lsp;
    }
    return !stop_vm;
}

void VM::run_until_frames_index(int target_frames_index, uint64_t max_instructions) {
    dispatch_loop(target_frames_index, max_instructions, false);
}

void VM::run(uint64_t max_instructions) {
    dispatch_loop(0, max_instructions, false);
}

void VM::execute_call(int num_args) {
    int callee_index = sp - 1 - num_args;
    if (callee_index < 0) {
        std::cerr << "[ VM Error ] OP_CALL: stack underflow (callee index)\n";
        return;
    }
    Ad_Object* callee = stack[callee_index];
    if (callee == nullptr) {
        std::cerr << "[ VM Error ] SEVERE ERROR: calling error - callee is nullptr\n";
        return;
    }
    Ad_Object_Type t = callee->Type();
    if (!g_vm_disable_async_spawn) {
        AdCompiledFunction* async_fn = nullptr;
        if (t == OBJ_CLOSURE) {
            async_fn = static_cast<AdClosureObject*>(callee)->fn;
        } else if (t == OBJ_BOUND_METHOD) {
            auto* bm = static_cast<AdBoundMethod*>(callee);
            if (bm != nullptr && bm->bound_method != nullptr) {
                async_fn = bm->bound_method->fn;
            }
        }
        if (async_fn != nullptr && async_fn->is_async) {
            execute_spawn(num_args);
            return;
        }
    }
    if (t == OBJ_CLOSURE) {
        call_closure(static_cast<AdClosureObject*>(callee), num_args);
    } else if (t == OBJ_BUILTIN) {
        call_builtin(static_cast<Ad_Builtin_Object*>(callee), num_args);
    } else if (t == OBJ_COMPILED_CLASS) {
        call_class(static_cast<AdCompiledClass*>(callee), num_args);
    } else if (t == OBJ_BOUND_METHOD) {
        call_bound_method(static_cast<AdBoundMethod*>(callee), num_args);
    } else if (t == OBJ_RUNTIME_BOUND_METHOD) {
        call_runtime_bound_method(static_cast<AdRuntimeBoundMethod*>(callee), num_args);
    } else {
        std::cerr << "[ VM Error ] SEVERE ERROR: calling error (unsupported callee type)\n";
        sp = callee_index;
        push(&NULLOBJECT);
    }
}

void VM::apply_default_arguments(AdCompiledFunction* fn, int& num_args) {
    if (fn == nullptr) {
        return;
    }
    const int num_params = fn->num_parameters;
    if (num_args >= num_params) {
        return;
    }
    const int num_defaults = static_cast<int>(fn->default_arg_values.size());
    if (num_args + num_defaults < num_params) {
        std::cerr << "ERROR: wrong number of arguments expecting: " << num_params
                  << " got: " << num_args << std::endl;
        return;
    }
    const int threshold = num_defaults - num_params + num_args;
    for (int i = 0; i < num_defaults; ++i) {
        if (i >= threshold) {
            Ad_Object* default_value = evaluate_default_arg_value(fn->default_arg_values[static_cast<size_t>(i)]);
            if (default_value != nullptr) {
                push(default_value);
            } else {
                push(&NULLOBJECT);
            }
            ++num_args;
        }
    }
}

Ad_Object* VM::evaluate_default_arg_value(Ad_Object* default_value) {
    if (default_value == nullptr) {
        return &NULLOBJECT;
    }
    if (default_value->Type() != OBJ_CLOSURE) {
        return default_value;
    }
    auto* cl = static_cast<AdClosureObject*>(default_value);
    if (cl->fn == nullptr) {
        return &NULLOBJECT;
    }
    const int frames_before = frames_index;
    const int sp_before = sp;
    push(cl);
    call_closure(cl, 0);
    run_until_frames_index(frames_before);
    if (sp > sp_before) {
        return pop();
    }
    return &NULLOBJECT;
}

void VM::call_closure(AdClosureObject* cl, int num_args) {
    if (cl == nullptr || cl->fn == nullptr) {
        std::cerr << "[ VM Error ] call_closure: null closure or function\n";
        return;
    }
    const int callee_index = sp - 1 - num_args;
    apply_default_arguments(cl->fn, num_args);
    if (num_args != cl->fn->num_parameters) {
        sp = callee_index;
        auto* err = new Ad_Error_Object("some error message here");
        if (gc != nullptr) {
            gc->addObject(err);
        }
        push(err);
        return;
    }
    Frame frame(cl, -1, sp - num_args, cl->bound_owner);
    push_frame(frame);
    const int min_locals = std::max(cl->fn->num_locals, 1);
    sp = frame.base_pointer + min_locals;
}

static AdCompiledFunction* vm_function_from_callee(Ad_Object* callee) {
    if (callee == nullptr) {
        return nullptr;
    }
    if (callee->Type() == OBJ_CLOSURE) {
        auto* cl = static_cast<AdClosureObject*>(callee);
        return cl != nullptr ? cl->fn : nullptr;
    }
    if (callee->Type() == OBJ_BOUND_METHOD) {
        auto* bm = static_cast<AdBoundMethod*>(callee);
        if (bm != nullptr && bm->bound_method != nullptr) {
            return bm->bound_method->fn;
        }
    }
    if (callee->Type() == OBJ_COMPILED_CLASS) {
        auto* klass = static_cast<AdCompiledClass*>(callee);
        if (klass == nullptr) {
            return nullptr;
        }
        AdClosureObject* ctor = lookup_class_method(klass, "constructor");
        if (ctor != nullptr && ctor->fn != nullptr) {
            return ctor->fn;
        }
    }
    return nullptr;
}

void VM::execute_call_kw(int num_pos, int num_kw) {
    std::unordered_map<std::string, Ad_Object*> kw_map;
    for (int i = 0; i < num_kw; ++i) {
        Ad_Object* name_obj = pop();
        Ad_Object* val = pop();
        kw_map[vm_property_field_name(name_obj)] = val;
    }

    const int callee_index = sp - 1 - num_pos;
    if (callee_index < 0) {
        std::cerr << "[ VM Error ] OP_CALL_KW: stack underflow\n";
        return;
    }

    Ad_Object* callee = stack[callee_index];
    AdCompiledFunction* fn = vm_function_from_callee(callee);
    if (fn == nullptr) {
        std::cerr << "[ VM Error ] OP_CALL_KW: unsupported callee type\n";
        sp = callee_index;
        push(&NULLOBJECT);
        return;
    }

    int remaining_params = fn->num_parameters;
    for (const std::string& pname : fn->parameter_names) {
        if (kw_map.find(pname) != kw_map.end()) {
            --remaining_params;
        }
    }
    if (remaining_params > num_pos + static_cast<int>(fn->default_arg_values.size())) {
        sp = callee_index;
        auto* err = new Ad_Error_Object("some error message here");
        if (gc != nullptr) {
            gc->addObject(err);
        }
        push(err);
        return;
    }

    std::vector<Ad_Object*> resolved(static_cast<size_t>(fn->num_parameters), nullptr);
    for (int i = 0; i < num_pos && i < fn->num_parameters; ++i) {
        resolved[static_cast<size_t>(i)] = stack[callee_index + 1 + i];
    }

    const int num_defaults = static_cast<int>(fn->default_arg_values.size());
    const int threshold = num_defaults - fn->num_parameters + num_pos;
    for (int i = 0; i < num_defaults; ++i) {
        if (i >= threshold) {
            const int param_idx = fn->num_parameters - num_defaults + i;
            if (param_idx >= 0 && param_idx < fn->num_parameters &&
                resolved[static_cast<size_t>(param_idx)] == nullptr) {
                resolved[static_cast<size_t>(param_idx)] = fn->default_arg_values[static_cast<size_t>(i)];
            }
        }
    }

    for (const auto& entry : kw_map) {
        for (size_t i = 0; i < fn->parameter_names.size(); ++i) {
            if (fn->parameter_names[i] == entry.first) {
                resolved[i] = entry.second;
            }
        }
    }

    for (int i = 0; i < fn->num_parameters; ++i) {
        if (resolved[static_cast<size_t>(i)] == nullptr) {
            sp = callee_index;
            auto* err = new Ad_Error_Object("some error message here");
            if (gc != nullptr) {
                gc->addObject(err);
            }
            push(err);
            return;
        }
    }

    sp = callee_index;
    push(callee);
    for (Ad_Object* arg : resolved) {
        push(arg);
    }
    if (callee->Type() == OBJ_COMPILED_CLASS) {
        call_class(static_cast<AdCompiledClass*>(callee), fn->num_parameters);
        return;
    }

    execute_call(fn->num_parameters);
}

void VM::call_builtin(Ad_Builtin_Object* builtin, int num_args) {
    std::vector<Ad_Object*> args;
    args.reserve(static_cast<size_t>(num_args));
    for (int i = sp - num_args; i < sp; ++i) {
        args.push_back(stack[i]);
    }
    sp = sp - num_args - 1;
    Ad_Object* result = nullptr;
    if (builtin->builtin_function == locals_builtin) {
        result = build_locals_hash();
    } else {
        result = builtin->builtin_function(args, nullptr, gc);
    }
    if (result != nullptr) {
        push(result);
    } else {
        push(nullptr);
    }
}

void VM::call_class(AdCompiledClass* cl, int num_args) {
    const int callee_index = sp - 1 - num_args;
    if (callee_index < 0) {
        std::cerr << "[ VM Error ] call_class: stack underflow\n";
        return;
    }

    AdClosureObject* ctor = lookup_class_method(cl, "constructor");
    if (ctor != nullptr && ctor->fn != nullptr) {
        AdCompiledFunction* ctor_fn = ctor->fn;
        const int num_defaults = static_cast<int>(ctor_fn->default_arg_values.size());
        if (num_args + num_defaults < ctor_fn->num_parameters) {
            sp = callee_index;
            auto* err = new Ad_Error_Object("some error message here");
            if (gc != nullptr) {
                gc->addObject(err);
            }
            push(err);
            return;
        }
    }

    std::vector<Ad_Object*> args;
    args.reserve(static_cast<size_t>(num_args));
    for (int i = 0; i < num_args; ++i) {
        args.push_back(stack[callee_index + 1 + i]);
    }
    std::vector<Ad_Object*> preserved;
    preserved.reserve(static_cast<size_t>(callee_index));
    for (int i = 0; i < callee_index; ++i) {
        preserved.push_back(stack[i]);
    }
    sp = callee_index;

    auto* instance = new AdCompiledInstance();
    instance->klass = cl;
    instance->definition_num_args = num_args;
    if (gc != nullptr) {
        gc->addObject(instance);
    }

    std::function<void(AdCompiledClass*)> run_field_initializers;
    run_field_initializers = [&](AdCompiledClass* klass) {
        if (klass == nullptr) {
            return;
        }
        for (AdCompiledClass* super : klass->supers) {
            run_field_initializers(super);
        }
        for (AdCompiledFunction* field_initializer : klass->field_initializers) {
            auto* closure = new AdClosureObject();
            closure->fn = field_initializer;
            closure->owns_fn = false;
            vm_track(gc, closure);
            AdBoundMethod bound_initializer(instance, closure);
            const int frames_before = frames_index;
            const int sp_before = sp;
            call_bound_method(&bound_initializer, 0);
            run_until_frames_index(frames_before);
            while (sp > sp_before) {
                pop();
            }
        }
    };
    run_field_initializers(cl);

    if (ctor != nullptr) {
        AdBoundMethod bound_constructor(instance, ctor);
        const int frames_before = frames_index;
        const int sp_before = sp;
        for (Ad_Object* arg : args) {
            push(arg);
        }
        call_bound_method(&bound_constructor, num_args);
        run_until_frames_index(frames_before);
        while (sp > sp_before) {
            pop();
        }
    }

    for (int i = 0; i < callee_index; ++i) {
        stack[i] = preserved[static_cast<size_t>(i)];
    }

    push(instance);
}

void VM::call_bound_method(AdBoundMethod* bm, int num_args) {
    if (bm == nullptr || bm->bound_method == nullptr || bm->bound_method->fn == nullptr) {
        std::cerr << "[ VM Error ] call_bound_method: invalid bound method\n";
        return;
    }
    const int callee_index = sp - 1 - num_args;
    apply_default_arguments(bm->bound_method->fn, num_args);
    if (num_args != bm->bound_method->fn->num_parameters) {
        sp = callee_index;
        std::cerr << "ERROR: wrong number of arguments expecting: " << bm->bound_method->fn->num_parameters
                  << " got: " << num_args << std::endl;
        push(&NULLOBJECT);
        return;
    }
    Frame frame(bm->bound_method, -1, sp - num_args, bm->owner);
    push_frame(frame);
    const int min_locals = std::max(bm->bound_method->fn->num_locals, 1);
    sp = frame.base_pointer + min_locals;
}

void VM::call_runtime_bound_method(AdRuntimeBoundMethod* bm, int num_args) {
    if (bm == nullptr || bm->receiver == nullptr) {
        std::cerr << "[ VM Error ] call_runtime_bound_method: invalid bound method\n";
        return;
    }

    std::vector<Ad_Object*> args;
    args.reserve(static_cast<size_t>(num_args));
    for (int i = sp - num_args; i < sp; ++i) {
        args.push_back(stack[i]);
    }
    sp = sp - num_args - 1;

    Ad_Object* result = nullptr;
    if (bm->receiver->Type() == OBJ_FILE) {
        auto* owner = static_cast<Ad_File_Object*>(bm->receiver);
        if (bm->method_name == "read") {
            if (owner->_operator == "r") {
                std::string data = read_file_content(owner->filename);
                result = new Ad_String_Object(data);
                if (gc != nullptr) {
                    gc->addObject(result);
                }
            }
        } else if (bm->method_name == "write") {
            if (owner->_operator.find('w') != std::string::npos) {
                if (!args.empty() && args[0] != nullptr) {
                    write_file_content(owner->filename, args[0]->repr());
                }
                result = &NULLOBJECT;
            } else if (owner->_operator.find('a') != std::string::npos) {
                if (!args.empty() && args[0] != nullptr) {
                    append_file_content(owner->filename, args[0]->repr());
                }
                result = &NULLOBJECT;
            }
        }
    } else if (bm->receiver->Type() == OBJ_SOCKET) {
        const std::string& method = bm->method_name;
        if (method == "create_server") {
            create_server(bm->receiver);
            result = &NULLOBJECT;
        } else if (method == "create_client") {
            create_client2(bm->receiver);
            result = &NULLOBJECT;
        } else if (method == "accept") {
            result = accept_socket(bm->receiver);
            if (gc != nullptr && result != nullptr) {
                gc->addObject(result);
            }
        } else if (method == "send") {
            if (!args.empty()) {
                send_socket(bm->receiver, args.at(0));
            }
            result = &NULLOBJECT;
        } else if (method == "read") {
            result = read_socket(bm->receiver);
            if (gc != nullptr && result != nullptr) {
                gc->addObject(result);
            }
        } else if (method == "readHTTP") {
            result = readHTTP(bm->receiver);
            if (gc != nullptr && result != nullptr) {
                gc->addObject(result);
            }
        } else if (method == "sendAndReadBackHTTP") {
            if (!args.empty()) {
                result = sendAndReadBackHTTP(bm->receiver, args.at(0));
                if (gc != nullptr && result != nullptr) {
                    gc->addObject(result);
                }
            }
        } else if (method == "sendAndReadBackHTTPS") {
            if (!args.empty()) {
                result = sendAndReadBackHTTPS(bm->receiver, args.at(0));
                if (gc != nullptr && result != nullptr) {
                    gc->addObject(result);
                }
            }
        } else if (method == "close") {
            close_socket(bm->receiver);
            result = &NULLOBJECT;
        } else {
            std::cout << "[ Ad ][ sock ] unknown method called on sock object\n";
            result = &NULLOBJECT;
        }
    } else if (bm->receiver->Type() == OBJ_THREAD) {
        static Environment thread_env;
        const std::string& method = bm->method_name;
        if (method == "callback" || method == "execute") {
            thread_callback(bm->receiver, args);
            result = &NULLOBJECT;
        } else if (method == "runAsync" || method == "start") {
            thread_async_run(bm->receiver, gc, thread_env);
            result = &NULLOBJECT;
        } else if (method == "runBlocking" || method == "join") {
            thread_blocking_run(bm->receiver, gc, thread_env);
            result = &NULLOBJECT;
        } else if (method == "await") {
            thread_await(bm->receiver, gc, thread_env);
            auto* thread_object = static_cast<Ad_Thread_Object*>(bm->receiver);
            result = thread_object->result != nullptr ? thread_object->result : &NULLOBJECT;
        } else {
            result = &NULLOBJECT;
        }
    }

    if (result == &NULLOBJECT &&
        bm->receiver != nullptr &&
        bm->receiver->Type() != OBJ_FILE) {
        push(nullptr);
    } else if (result != nullptr) {
        push(result);
    } else {
        push(nullptr);
    }
}

Ad_Object *VM::last_popped_stack_element() {
    if (sp <= 0) {
        return nullptr;
    }
    return stack[sp - 1];
}

Frame* VM::current_frame() {
    if (frames_index == 0) {
        return nullptr;
    }
    return &frames[frames_index - 1];
}

void VM::push_frame(const Frame& f) {
    if (frames_index >= static_cast<int>(frames.size())) {
        frames.push_back(f);
    } else {
        frames[frames_index] = f;
    }
    frames_index += 1;
}

Frame VM::pop_frame() {
    frames_index -= 1;
    return frames[frames_index];
}

void VM::push(Ad_Object* obj) {
    if (sp >= stackSize) {
        std::cerr << "[ VM Error ] Stack overflow!" << std::endl;
        return;
    }
    stack[sp] = obj;
    sp++;
}

Ad_Object* VM::pop() {
    if (sp - 1 < 0) {
        std::cout << "[ VM Error ] Stack underflow! stack error: index out of bounds" << std::endl;
        return nullptr;
    }
    Ad_Object* result = stack[sp - 1];
    sp--;
    return result;
}

void VM::execute_binary_operation(OpCodeType opcode) {
    if (sp < 2) {
        std::cerr << "Not enough elements on stack for binary operation" << std::endl;
        return;
    }
    
    Ad_Object* right = pop();
    Ad_Object* left = pop();
        
    // Perform the operation based on the opcode
    Ad_Object* result = nullptr;
    
    bool left_is_int = left->Type() == OBJ_INT;
    bool right_is_int = right->Type() == OBJ_INT;
    bool left_is_float = left->Type() == OBJ_FLOAT;
    bool right_is_float = right->Type() == OBJ_FLOAT;

    bool left_is_string = left->Type() == OBJ_STRING;
    bool right_is_string = right->Type() == OBJ_STRING;

    if (left_is_int && right_is_int) {
        const int left_val = static_cast<Ad_Integer_Object*>(left)->value;
        const int right_val = static_cast<Ad_Integer_Object*>(right)->value;
        switch (opcode) {
            case OP_ADD:
                result = ad_make_integer(gc, left_val + right_val);
                break;
            case OP_SUB:
                result = ad_make_integer(gc, left_val - right_val);
                break;
            case OP_MULTIPLY:
                result = ad_make_integer(gc, left_val * right_val);
                break;
            case OP_DIVIDE:
                if (right_val == 0) {
                    std::cerr << "[ VM Error ] Division by zero!" << std::endl;
                    return;
                }
                result = ad_make_integer(gc, left_val / right_val);
                break;
            case OP_MOD:
                if (right_val == 0) {
                    std::cerr << "[ VM Error ] Modulo by zero!" << std::endl;
                    return;
                }
                result = ad_make_integer(gc, left_val % right_val);
                break;
            default:
                std::cerr << "[ VM Error ] Unknown binary operation opcode: " << opcode << std::endl;
                return;
        }
        push(result);
        return;
    }

    if ((left_is_int || left_is_float) && (right_is_int || right_is_float)) {
        bool use_float = left_is_float || right_is_float;
        float left_val = left_is_float ? static_cast<Ad_Float_Object*>(left)->value
                                       : static_cast<float>(static_cast<Ad_Integer_Object*>(left)->value);
        float right_val = right_is_float ? static_cast<Ad_Float_Object*>(right)->value
                                         : static_cast<float>(static_cast<Ad_Integer_Object*>(right)->value);

        switch (opcode) {
            case OP_ADD:
                if (use_float) {
                    result = new Ad_Float_Object(left_val + right_val);
                } else {
                    result = new Ad_Integer_Object(static_cast<int>(left_val + right_val));
                }
                break;
            case OP_SUB:
                if (use_float) {
                    result = new Ad_Float_Object(left_val - right_val);
                } else {
                    result = new Ad_Integer_Object(static_cast<int>(left_val - right_val));
                }
                break;
            case OP_MULTIPLY:
                if (use_float) {
                    result = new Ad_Float_Object(left_val * right_val);
                } else {
                    result = new Ad_Integer_Object(static_cast<int>(left_val * right_val));
                }
                break;
            case OP_DIVIDE:
                if (right_val == 0.0f) {
                    std::cerr << "[ VM Error ] Division by zero!" << std::endl;
                    return;
                }
                if (use_float) {
                    result = new Ad_Float_Object(left_val / right_val);
                } else {
                    result = new Ad_Integer_Object(static_cast<int>(left_val / right_val));
                }
                break;
            case OP_MOD:
                if (use_float) {
                    result = new Ad_Float_Object(std::fmod(left_val, right_val));
                } else {
                    const int left_int = static_cast<int>(left_val);
                    const int right_int = static_cast<int>(right_val);
                    if (right_int == 0) {
                        std::cerr << "[ VM Error ] Modulo by zero!" << std::endl;
                        return;
                    }
                    result = new Ad_Integer_Object(left_int % right_int);
                }
                break;
            default:
                std::cerr << "[ VM Error ] Unknown binary operation opcode: " << opcode << std::endl;
                return;
        }
    } else if (opcode == OP_ADD) {
        if (left_is_string || right_is_string) {
            const std::string left_str = left_is_string
                                             ? static_cast<Ad_String_Object*>(left)->value
                                             : (left != nullptr ? left->repr() : "null");
            const std::string right_str = right_is_string
                                              ? static_cast<Ad_String_Object*>(right)->value
                                              : (right != nullptr ? right->repr() : "null");
            result = new Ad_String_Object(left_str + right_str);
        } else {
            std::cerr << "[ VM Error ] Unsupported types for binary operation" << std::endl;
            return;
        }
    } else if (opcode == OP_SUB && left_is_string && right_is_string) {
        std::string left_str = static_cast<Ad_String_Object*>(left)->value;
        const std::string& right_str = static_cast<Ad_String_Object*>(right)->value;
        size_t pos = left_str.find(right_str);
        if (pos != std::string::npos) {
            left_str.erase(pos, right_str.size());
        }
        result = new Ad_String_Object(left_str);
    } else {
        std::cerr << "[ VM Error ] Unsupported types for binary operation" << std::endl;
        return;
    }
    
    if (result != nullptr) {
        vm_track(gc, result);
        push(result);
    }
}

void VM::execute_comparison(OpCodeType opcode) {
    if (sp < 2) {
        std::cerr << "[ VM Error ] Not enough elements on stack for comparison" << std::endl;
        return;
    }

    Ad_Object* right = pop();
    Ad_Object* left = pop();

    bool left_is_int = left->Type() == OBJ_INT;
    bool right_is_int = right->Type() == OBJ_INT;
    bool left_is_float = left->Type() == OBJ_FLOAT;
    bool right_is_float = right->Type() == OBJ_FLOAT;

    bool left_is_string = left->Type() == OBJ_STRING;
    bool right_is_string = right->Type() == OBJ_STRING;

    if (left_is_int && right_is_int) {
        const int left_val = static_cast<Ad_Integer_Object*>(left)->value;
        const int right_val = static_cast<Ad_Integer_Object*>(right)->value;
        bool comparison_result = false;
        switch (opcode) {
            case OP_EQUAL:
                comparison_result = left_val == right_val;
                break;
            case OP_NOTEQUAL:
                comparison_result = left_val != right_val;
                break;
            case OP_GREATERTHAN:
                comparison_result = left_val > right_val;
                break;
            case OP_GREATERTHAN_EQUAL:
                comparison_result = left_val >= right_val;
                break;
            default:
                std::cerr << "[ VM Error ] Unknown comparison opcode: " << opcode << std::endl;
                return;
        }
        push(native_bool_to_boolean_object(comparison_result));
        return;
    }

    if ((left_is_int || left_is_float) && (right_is_int || right_is_float)) {
        float left_val = left_is_float ? static_cast<Ad_Float_Object*>(left)->value
                                       : static_cast<float>(static_cast<Ad_Integer_Object*>(left)->value);
        float right_val = right_is_float ? static_cast<Ad_Float_Object*>(right)->value
                                         : static_cast<float>(static_cast<Ad_Integer_Object*>(right)->value);
        bool comparison_result = false;
        switch (opcode) {
            case OP_EQUAL:
                comparison_result = left_val == right_val;
                break;
            case OP_NOTEQUAL:
                comparison_result = left_val != right_val;
                break;
            case OP_GREATERTHAN:
                comparison_result = left_val > right_val;
                break;
            case OP_GREATERTHAN_EQUAL:
                comparison_result = left_val >= right_val;
                break;
            default:
                std::cerr << "[ VM Error ] Unknown comparison opcode: " << opcode << std::endl;
                return;
        }
        push(native_bool_to_boolean_object(comparison_result));
        return;
    }

    if (left_is_string && right_is_string) {
        const std::string& left_val = static_cast<Ad_String_Object*>(left)->value;
        const std::string& right_val = static_cast<Ad_String_Object*>(right)->value;
        bool comparison_result = false;
        switch (opcode) {
            case OP_EQUAL:
                comparison_result = left_val == right_val;
                break;
            case OP_NOTEQUAL:
                comparison_result = left_val != right_val;
                break;
            default:
                std::cerr << "[ VM Error ] Unsupported types for comparison operation" << std::endl;
                return;
        }
        push(native_bool_to_boolean_object(comparison_result));
        return;
    }

    if (left->Type() == OBJ_NULL || right->Type() == OBJ_NULL) {
        bool both_null = is_nullish(left) && is_nullish(right);
        bool comparison_result = false;
        switch (opcode) {
            case OP_EQUAL:
                comparison_result = both_null;
                break;
            case OP_NOTEQUAL:
                comparison_result = !both_null;
                break;
            default:
                std::cerr << "[ VM Error ] Unsupported types for comparison operation" << std::endl;
                return;
        }
        push(native_bool_to_boolean_object(comparison_result));
        return;
    }

    if (left->Type() == OBJ_HASH && right->Type() == OBJ_HASH) {
        bool equal = vm_objects_equal(left, right);
        bool comparison_result = false;
        switch (opcode) {
            case OP_EQUAL:
                comparison_result = equal;
                break;
            case OP_NOTEQUAL:
                comparison_result = !equal;
                break;
            default:
                std::cerr << "[ VM Error ] Unsupported types for comparison operation" << std::endl;
                return;
        }
        push(native_bool_to_boolean_object(comparison_result));
        return;
    }

    if (left->Type() == OBJ_LIST && right->Type() == OBJ_LIST) {
        bool equal = vm_objects_equal(left, right);
        bool comparison_result = false;
        switch (opcode) {
            case OP_EQUAL:
                comparison_result = equal;
                break;
            case OP_NOTEQUAL:
                comparison_result = !equal;
                break;
            default:
                std::cerr << "[ VM Error ] Unsupported types for comparison operation" << std::endl;
                return;
        }
        push(native_bool_to_boolean_object(comparison_result));
        return;
    }

    bool result = false;
    switch (opcode) {
        case OP_EQUAL:
            result = left == right;
            break;
        case OP_NOTEQUAL:
            result = left != right;
            break;
        default:
            std::cerr << "[ VM Error ] Unsupported types for comparison operation" << std::endl;
            return;
    }
    push(native_bool_to_boolean_object(result));
}

void VM::execute_bang_operator() {
    Ad_Object* operand = pop();
    push(native_bool_to_boolean_object(!is_truthy(operand)));
}

void VM::execute_minus_operator() {
    Ad_Object* operand = pop();
    if (operand == nullptr) {
        std::cerr << "[ VM Error ] Null operand for unary minus" << std::endl;
        return;
    }
    if (operand->Type() == OBJ_INT) {
        push(ad_make_integer(gc, -static_cast<Ad_Integer_Object*>(operand)->value));
        return;
    }
    if (operand->Type() == OBJ_FLOAT) {
        auto* value = new Ad_Float_Object(-static_cast<Ad_Float_Object*>(operand)->value);
        vm_track(gc, value);
        push(value);
        return;
    }
    std::cerr << "[ VM Error ] Unsupported type for unary minus" << std::endl;
}

Ad_Object* VM::native_bool_to_boolean_object(bool value) {
    if (value) {
        return &TRUE;
    }
    return &FALSE;
}

bool VM::is_truthy(Ad_Object* obj) {
    if (obj == nullptr) return false;
    if (obj == &NULLOBJECT) return false;
    if (obj == &TRUE) return true;
    if (obj == &FALSE) return false;
    return true;
}

Ad_Object* VM::build_array(int start_index, int end_index) {
    std::vector<Ad_Object*> elements;
    for (int i = start_index; i < end_index; i++) {
        elements.push_back(stack[i]);
    }
    auto* array = new Ad_List_Object(elements);
    vm_track(gc, array);
    return array;
}

Ad_Object* VM::build_hash(int start_index, int end_index) {
    std::unordered_map<std::string, HashPair> hashed_pairs;
    std::hash<std::string> hash_string;
    for (int i = start_index; i < end_index; i += 2) {
        Ad_Object* key = stack[i];
        Ad_Object* value = stack[i + 1];
        HashPair pair(key, value);
        std::string hash_key = std::to_string(hash_string(key->Hash()));
        hashed_pairs[hash_key] = pair;
    }
    auto* hash = new Ad_Hash_Object(hashed_pairs);
    vm_track(gc, hash);
    return hash;
}

void VM::execute_index_expression(Ad_Object* left, Ad_Object* index) {
    if (left->Type() == OBJ_LIST) {
        execute_array_index(left, index);
        return;
    }
    if (left->Type() == OBJ_HASH) {
        execute_hash_index(left, index);
        return;
    }
    if (left->Type() == OBJ_STRING) {
        execute_string_index(left, index);
        return;
    }
    push(&NULLOBJECT);
}

void VM::execute_set_index_expression(Ad_Object* left, Ad_Object* index, Ad_Object* value) {
    if (left == nullptr || index == nullptr) {
        return;
    }
    if (left->Type() == OBJ_LIST && index->Type() == OBJ_INT) {
        int i = static_cast<Ad_Integer_Object*>(index)->value;
        auto* list_obj = static_cast<Ad_List_Object*>(left);
        if (i >= 0 && i < static_cast<int>(list_obj->elements.size())) {
            list_obj->elements[static_cast<size_t>(i)] = value;
        }
        return;
    }
    if (left->Type() == OBJ_HASH) {
        std::hash<std::string> hash_string;
        auto* hash_obj = static_cast<Ad_Hash_Object*>(left);
        HashPair hash_pair(index, value);
        std::string hash_key = std::to_string(hash_string(index->Hash()));
        auto it = hash_obj->pairs.find(hash_key);
        if (it == hash_obj->pairs.end()) {
            hash_obj->pairs.insert(std::make_pair(hash_key, hash_pair));
        } else {
            it->second = hash_pair;
        }
    }
}

void VM::execute_array_index(Ad_Object* left, Ad_Object* index) {
    int i = ((Ad_Integer_Object*)index)->value;
    int max = static_cast<int>(((Ad_List_Object*)left)->elements.size());
    if (i < 0 || i >= max) {
        push(&NULLOBJECT);
    } else {
        push(((Ad_List_Object*)left)->elements[i]);
    }
}

void VM::execute_string_index(Ad_Object* left, Ad_Object* index) {
    if (index == nullptr || index->Type() != OBJ_INT) {
        push(&NULLOBJECT);
        return;
    }
    auto* str_obj = static_cast<Ad_String_Object*>(left);
    const int idx = static_cast<Ad_Integer_Object*>(index)->value;
    if (idx < 0 || idx >= static_cast<int>(str_obj->value.size())) {
        push(&NULLOBJECT);
        return;
    }
    push(new Ad_String_Object(str_obj->value.substr(static_cast<size_t>(idx), 1)));
    vm_track(gc, stack[sp - 1]);
}

void VM::execute_slice_expression(Ad_Object* left, Ad_Object* start, Ad_Object* end, Ad_Object* step) {
    if (left == nullptr) {
        push(&NULLOBJECT);
        return;
    }

    const bool start_is_int = !is_nullish(start) && start->Type() == OBJ_INT;
    const bool end_is_int = !is_nullish(end) && end->Type() == OBJ_INT;
    const bool step_is_int = !is_nullish(step) && step->Type() == OBJ_INT;

    if (left->Type() == OBJ_LIST) {
        if (start_is_int && end_is_int && (is_nullish(step) || step_is_int)) {
            int i3 = step_is_int ? int_value(step) : 1;
            push(vm_new_sub_list(left, int_value(start), int_value(end), i3, gc));
            return;
        }
        if (is_nullish(start) && end_is_int && (is_nullish(step) || step_is_int)) {
            int i3 = step_is_int ? int_value(step) : 1;
            int i1 = i3 > 0 ? 0 : INT_MAX;
            push(vm_new_sub_list(left, i1, int_value(end), i3, gc));
            return;
        }
        if (start_is_int && is_nullish(end) && (is_nullish(step) || step_is_int)) {
            int i3 = step_is_int ? int_value(step) : 1;
            int i2 = i3 > 0 ? static_cast<int>(static_cast<Ad_List_Object*>(left)->elements.size()) : -INT_MAX;
            push(vm_new_sub_list(left, int_value(start), i2, i3, gc));
            return;
        }
        if (is_nullish(start) && is_nullish(end) && (is_nullish(step) || step_is_int)) {
            int i3 = step_is_int ? int_value(step) : 1;
            if (i3 > 0) {
                push(vm_new_sub_list(left, 0, static_cast<int>(static_cast<Ad_List_Object*>(left)->elements.size()), i3, gc));
            } else {
                push(vm_new_sub_list(left, static_cast<int>(static_cast<Ad_List_Object*>(left)->elements.size()) - 1, -INT_MAX, i3, gc));
            }
            return;
        }
        if (is_nullish(start) && is_nullish(end) && is_nullish(step)) {
            int max = static_cast<int>(static_cast<Ad_List_Object*>(left)->elements.size());
            push(vm_new_sub_list(left, 0, max, 1, gc));
            return;
        }
    }

    if (left->Type() == OBJ_STRING) {
        if (start_is_int && end_is_int && (is_nullish(step) || step_is_int)) {
            int max = static_cast<int>(static_cast<Ad_String_Object*>(left)->value.size());
            int idx = int_value(start);
            int idx_end = int_value(end);
            int idx_step = step_is_int ? int_value(step) : 1;

            if (idx < -max) idx = -max;
            if (idx < 0) idx += max;
            if (idx >= max) idx = max;
            if (idx_end < -max) idx_end = -max;
            if (idx_end < 0) idx_end += max;
            if (idx_end >= max) idx_end = max;
            if (idx < idx_end && idx_step < 0) {
                auto* empty = new Ad_String_Object("");
                vm_track(gc, empty);
                push(empty);
                return;
            }
            if (idx > idx_end && idx_step > 0) {
                auto* empty = new Ad_String_Object("");
                vm_track(gc, empty);
                push(empty);
                return;
            }
            push(vm_new_sub_string(left, int_value(start), int_value(end), idx_step, gc));
            return;
        }
        if (is_nullish(start) && end_is_int && (is_nullish(step) || step_is_int)) {
            int inc = step_is_int ? int_value(step) : 1;
            int end_val = int_value(end);
            auto* target = static_cast<Ad_String_Object*>(left);
            if (end_val < 0) {
                end_val += static_cast<int>(target->value.size());
            }
            push(vm_new_sub_string(target, 0, end_val, inc, gc));
            return;
        }
        if (start_is_int && is_nullish(end) && (is_nullish(step) || step_is_int)) {
            auto* target = static_cast<Ad_String_Object*>(left);
            int inc = step_is_int ? int_value(step) : 1;
            push(vm_new_sub_string(target, int_value(start), static_cast<int>(target->value.size()), inc, gc));
            return;
        }
        if (is_nullish(start) && is_nullish(end) && (is_nullish(step) || step_is_int)) {
            auto* target = static_cast<Ad_String_Object*>(left);
            int inc = step_is_int ? int_value(step) : 1;
            int end_val = inc >= 0 ? static_cast<int>(target->value.size()) : static_cast<int>(target->value.size()) - 1;
            push(vm_new_sub_string(target, 0, end_val, inc, gc));
            return;
        }
        if (is_nullish(start) && is_nullish(end) && is_nullish(step)) {
            auto* copy = new Ad_String_Object(static_cast<Ad_String_Object*>(left)->value);
            vm_track(gc, copy);
            push(copy);
            return;
        }
    }

    push(&NULLOBJECT);
}

void VM::execute_hash_index(Ad_Object* left, Ad_Object* index) {
    std::hash<std::string> hash_string;
    std::string hash_key = std::to_string(hash_string(index->Hash()));
    auto it = ((Ad_Hash_Object*)left)->pairs.find(hash_key);
    if (it != ((Ad_Hash_Object*)left)->pairs.end()) {
        push(it->second.value);
    } else {
        push(&NULLOBJECT);
    }
}

AdCompiledInstance* VM::current_bound_instance() {
    for (int i = frames_index - 1; i >= 0; --i) {
        if (frames[i].bound_instance != nullptr) {
            return frames[i].bound_instance;
        }
    }
    return nullptr;
}

Ad_Object* VM::build_locals_hash() {
    std::unordered_map<std::string, HashPair> pairs;
    std::hash<std::string> hash_string;

    Frame* frame = current_frame();
    if (frame != nullptr && frame->cl != nullptr && frame->cl->fn != nullptr && frames_index > 1) {
        for (const auto& entry : frame->cl->fn->local_names) {
            const int slot = frame->base_pointer + entry.second;
            if (slot < 0 || slot >= stackSize) {
                continue;
            }
            Ad_Object* value = stack[slot];
            if (value == nullptr) {
                continue;
            }
            auto* key = new Ad_String_Object(entry.first);
            if (gc != nullptr) {
                gc->addObject(key);
            }
            HashPair hash_pair(key, value);
            pairs.insert(std::make_pair(std::to_string(hash_string(key->Hash())), hash_pair));
        }
        auto* hash_object = new Ad_Hash_Object(pairs);
        if (gc != nullptr) {
            gc->addObject(hash_object);
        }
        return hash_object;
    }

    if (frame != nullptr && frame->cl != nullptr && frame->cl->fn != nullptr && frames_index == 1) {
        for (const auto& entry : frame->cl->fn->local_names) {
            const int slot = frame->base_pointer + entry.second;
            if (slot < 0 || slot >= stackSize) {
                continue;
            }
            Ad_Object* value = stack[slot];
            if (value == nullptr) {
                continue;
            }
            auto* key = new Ad_String_Object(entry.first);
            if (gc != nullptr) {
                gc->addObject(key);
            }
            HashPair hash_pair(key, value);
            pairs.insert(std::make_pair(std::to_string(hash_string(key->Hash())), hash_pair));
        }
    }

    for (size_t i = 0; i < global_names.size(); ++i) {
        const std::string& name = global_names[i];
        if (name.empty()) {
            continue;
        }
        if (bootstrap_global_names.count(name) > 0) {
            continue;
        }
        if (i >= globals.size() || globals[i] == nullptr) {
            continue;
        }
        auto* key = new Ad_String_Object(name);
        if (gc != nullptr) {
            gc->addObject(key);
        }
        HashPair hash_pair(key, globals[i]);
        pairs.insert(std::make_pair(std::to_string(hash_string(key->Hash())), hash_pair));
    }

    auto* hash_object = new Ad_Hash_Object(pairs);
    if (gc != nullptr) {
        gc->addObject(hash_object);
    }
    return hash_object;
}

void VM::ensure_instance_field_capacity(AdCompiledInstance* inst, int index) {
    if (inst == nullptr || index < 0) {
        return;
    }
    const size_t needed = static_cast<size_t>(index) + 1;
    if (inst->fields.size() < needed) {
        inst->fields.resize(needed, nullptr);
    }
}

void VM::register_instance_field_name(AdCompiledInstance* inst, const std::string& name, int index) {
    if (inst == nullptr || inst->klass == nullptr) {
        return;
    }
    inst->klass->field_name_to_index[name] = index;
}

int VM::lookup_instance_field_index(AdCompiledInstance* inst, const std::string& name) {
    if (inst == nullptr || inst->klass == nullptr) {
        return -1;
    }
    auto it = inst->klass->field_name_to_index.find(name);
    if (it == inst->klass->field_name_to_index.end()) {
        return -1;
    }
    return it->second;
}

std::string vm_property_field_name(Ad_Object* field_name_obj) {
    if (field_name_obj == nullptr) {
        return "";
    }
    if (field_name_obj->Type() == OBJ_STRING) {
        return static_cast<Ad_String_Object*>(field_name_obj)->value;
    }
    return field_name_obj->Inspect();
}

void VM::push_bound_instance_member(AdCompiledInstance* inst, const std::string& name) {
    if (inst == nullptr) {
        push(&NULLOBJECT);
        return;
    }
    const int index = lookup_instance_field_index(inst, name);
    if (index >= 0 && index < static_cast<int>(inst->fields.size())) {
        Ad_Object* value = inst->fields[static_cast<size_t>(index)];
        if (value != nullptr) {
            push(value);
            return;
        }
    }
    if (inst->klass != nullptr) {
        AdClosureObject* method = lookup_class_method(inst->klass, name);
        if (method != nullptr) {
            auto* bound = new AdBoundMethod(inst, method);
            if (gc != nullptr) {
                gc->addObject(bound);
            }
            push(bound);
            return;
        }
    }
    push(&NULLOBJECT);
}

void VM::execute_get_property_sym(int sym_index) {
    if (sp <= 0) {
        std::cerr << "[ VM Error ] OP_GET_PROPERTY_SYM: stack underflow\n";
        return;
    }
    Ad_Object* field_name_obj = pop();

    AdCompiledInstance* inst = current_bound_instance();
    if (inst == nullptr) {
        std::cerr << "[ VM Error ] OP_GET_PROPERTY_SYM: no bound instance\n";
        push(&NULLOBJECT);
        return;
    }
    int index = sym_index;
    if (sym_index == 65535) {
        const std::string field_name = vm_property_field_name(field_name_obj);
        push_bound_instance_member(inst, field_name);
        return;
    }
    if (index < 0 || index >= static_cast<int>(inst->fields.size())) {
        push(&NULLOBJECT);
        return;
    }
    Ad_Object* value = inst->fields[static_cast<size_t>(index)];
    if (value != nullptr) {
        push(value);
    } else {
        push(&NULLOBJECT);
    }
}

void VM::execute_patch_property_sym(int sym_index) {
    if (sp < 2) {
        std::cerr << "[ VM Error ] OP_PATCH_PROPERTY_SYM: stack underflow\n";
        return;
    }
    Ad_Object* field_name_obj = pop();
    Ad_Object* value = pop();

    AdCompiledInstance* inst = current_bound_instance();
    if (inst == nullptr) {
        std::cerr << "[ VM Error ] OP_PATCH_PROPERTY_SYM: no bound instance\n";
        return;
    }
    const std::string field_name = vm_property_field_name(field_name_obj);
    int index = sym_index;
    if (sym_index == 65535) {
        index = lookup_instance_field_index(inst, field_name);
        if (index < 0) {
            index = static_cast<int>(inst->fields.size());
            register_instance_field_name(inst, field_name, index);
        }
    }
    ensure_instance_field_capacity(inst, index);
    inst->fields[static_cast<size_t>(index)] = value;
    if (sym_index != 65535) {
        register_instance_field_name(inst, field_name, index);
    }
}

void VM::execute_get_property() {
    if (sp < 2) {
        std::cerr << "[ VM Error ] OP_GET_PROPERTY: stack underflow\n";
        return;
    }
    Ad_Object* field_name_obj = pop();
    Ad_Object* owner = pop();
    if (owner == nullptr || owner->Type() != OBJ_COMPILED_INSTANCE) {
        push(&NULLOBJECT);
        return;
    }
    auto* inst = static_cast<AdCompiledInstance*>(owner);
    const std::string field_name = vm_property_field_name(field_name_obj);
    push_bound_instance_member(inst, field_name);
}

void VM::execute_set_property() {
    if (sp < 3) {
        std::cerr << "[ VM Error ] OP_SET_PROPERTY: stack underflow\n";
        return;
    }
    Ad_Object* field_name_obj = pop();
    Ad_Object* value = pop();
    Ad_Object* owner = pop();
    if (owner == nullptr || owner->Type() != OBJ_COMPILED_INSTANCE) {
        std::cerr << "[ VM Error ] OP_SET_PROPERTY: owner is not a compiled instance\n";
        return;
    }
    auto* inst = static_cast<AdCompiledInstance*>(owner);
    const std::string field_name = vm_property_field_name(field_name_obj);
    int index = lookup_instance_field_index(inst, field_name);
    if (index < 0) {
        index = static_cast<int>(inst->fields.size());
        register_instance_field_name(inst, field_name, index);
    }
    ensure_instance_field_capacity(inst, index);
    inst->fields[static_cast<size_t>(index)] = value;
}

void VM::execute_get_method() {
    if (sp < 2) {
        std::cerr << "[ VM Error ] OP_GET_METHOD: stack underflow\n";
        return;
    }
    Ad_Object* name_obj = pop();
    Ad_Object* owner = pop();
    if (owner == nullptr) {
        push(&NULLOBJECT);
        return;
    }
    const std::string method_name = vm_property_field_name(name_obj);
    if (owner->Type() == OBJ_COMPILED_INSTANCE) {
        auto* inst = static_cast<AdCompiledInstance*>(owner);
        if (inst->klass == nullptr) {
            push(&NULLOBJECT);
            return;
        }
        AdClosureObject* method = lookup_class_method(inst->klass, method_name);
        if (method != nullptr) {
            auto* bound = new AdBoundMethod(inst, method);
            if (gc != nullptr) {
                gc->addObject(bound);
            }
            push(bound);
            return;
        }
        const int field_index = lookup_instance_field_index(inst, method_name);
        if (field_index >= 0 && field_index < static_cast<int>(inst->fields.size())) {
            Ad_Object* field_val = inst->fields[static_cast<size_t>(field_index)];
            if (field_val != nullptr && field_val->Type() == OBJ_CLOSURE) {
                auto* bound = new AdBoundMethod(inst, static_cast<AdClosureObject*>(field_val));
                if (gc != nullptr) {
                    gc->addObject(bound);
                }
                push(bound);
                return;
            }
            // Callback fields may already hold a bound method (e.g. Route.handler = controller.home).
            if (field_val != nullptr &&
                (field_val->Type() == OBJ_BOUND_METHOD || field_val->Type() == OBJ_RUNTIME_BOUND_METHOD)) {
                push(field_val);
                return;
            }
        }
        push(&NULLOBJECT);
        return;
    }
    if (owner->Type() == OBJ_FILE) {
        auto* bound = new AdRuntimeBoundMethod(owner, method_name);
        if (gc != nullptr) {
            gc->addObject(bound);
        }
        push(bound);
        return;
    }
    if (owner->Type() == OBJ_SOCKET || owner->Type() == OBJ_THREAD) {
        auto* bound = new AdRuntimeBoundMethod(owner, method_name);
        if (gc != nullptr) {
            gc->addObject(bound);
        }
        push(bound);
        return;
    }
    push(&NULLOBJECT);
}

void VM::execute_get_super_method() {
    if (sp < 3) {
        std::cerr << "[ VM Error ] OP_GET_SUPER_METHOD: stack underflow\n";
        return;
    }
    Ad_Object* method_name_obj = pop();
    Ad_Object* parent_name_obj = pop();
    Ad_Object* owner = pop();
    if (owner == nullptr || owner->Type() != OBJ_COMPILED_INSTANCE) {
        push(&NULLOBJECT);
        return;
    }
    auto* inst = static_cast<AdCompiledInstance*>(owner);
    if (inst->klass == nullptr) {
        push(&NULLOBJECT);
        return;
    }
    const std::string parent_name = vm_property_field_name(parent_name_obj);
    const std::string method_name = vm_property_field_name(method_name_obj);
    auto parent_it = inst->klass->super_classes_by_name.find(parent_name);
    if (parent_it == inst->klass->super_classes_by_name.end() || parent_it->second == nullptr) {
        push(&NULLOBJECT);
        return;
    }
    auto method_it = parent_it->second->methods.find(method_name);
    if (method_it == parent_it->second->methods.end() || method_it->second == nullptr) {
        push(&NULLOBJECT);
        return;
    }
    auto* bound = new AdBoundMethod(inst, method_it->second);
    if (gc != nullptr) {
        gc->addObject(bound);
    }
    push(bound);
}

void VM::execute_get_this() {
    Frame* frame = current_frame();
    if (frame != nullptr && frame->bound_instance != nullptr) {
        push(frame->bound_instance);
        return;
    }
    if (frame != nullptr && frame->cl != nullptr && frame->cl->bound_owner != nullptr) {
        push(frame->cl->bound_owner);
        return;
    }
    push(&NULLOBJECT);
}

void VM::execute_set_method() {
    if (sp < 3) {
        std::cerr << "[ VM Error ] OP_SET_METHOD: stack underflow\n";
        return;
    }
    Ad_Object* name_obj = pop();
    Ad_Object* method_obj = pop();
    if (method_obj == nullptr || method_obj->Type() != OBJ_CLOSURE) {
        std::cerr << "[ VM Error ] OP_SET_METHOD: expected closure\n";
        return;
    }
    if (sp <= 0 || stack[sp - 1] == nullptr || stack[sp - 1]->Type() != OBJ_COMPILED_CLASS) {
        std::cerr << "[ VM Error ] OP_SET_METHOD: expected compiled class on stack\n";
        return;
    }
    auto* klass = static_cast<AdCompiledClass*>(stack[sp - 1]);
    klass->methods[vm_property_field_name(name_obj)] = static_cast<AdClosureObject*>(method_obj);
}

int VM::find_or_add_global_index(const std::string& name) {
    for (size_t i = 0; i < global_names.size(); ++i) {
        if (global_names[i] == name) {
            return static_cast<int>(i);
        }
    }
    global_names.push_back(name);
    return static_cast<int>(global_names.size() - 1);
}

Environment* VM::create_eval_environment(GarbageCollector* eval_gc) {
    auto* env = new Environment();
    env->isGlobalEnvironment = true;
    for (size_t i = 0; i < global_names.size(); ++i) {
        const std::string& name = global_names[i];
        if (name.empty()) {
            continue;
        }
        if (i < globals.size() && globals[i] != nullptr) {
            env->store[name] = globals[i];
        }
    }
    for (int i = 0; AD_VM_BUILTIN_NAMES[i] != nullptr; ++i) {
        Ad_Object* builtin_obj = vm_get_builtin_object(i);
        if (builtin_obj != nullptr) {
            env->store[std::string(AD_VM_BUILTIN_NAMES[i])] = builtin_obj;
        }
    }
    if (eval_gc != nullptr) {
        eval_gc->addEnvironment(env);
    }
    return env;
}

void VM::sync_globals_from_environment(Environment* env) {
    if (env == nullptr) {
        return;
    }
    for (const auto& entry : env->store) {
        bool skip = false;
        for (int i = 0; AD_VM_BUILTIN_NAMES[i] != nullptr; ++i) {
            if (entry.first == AD_VM_BUILTIN_NAMES[i]) {
                skip = true;
                break;
            }
        }
        if (skip || bootstrap_global_names.count(entry.first) > 0) {
            continue;
        }
        int idx = -1;
        for (size_t i = 0; i < global_names.size(); ++i) {
            if (global_names[i] == entry.first) {
                idx = static_cast<int>(i);
                break;
            }
        }
        if (idx < 0) {
            continue;
        }
        if (idx >= static_cast<int>(globals.size())) {
            globals.resize(static_cast<size_t>(idx) + 1, nullptr);
        }
        globals[static_cast<size_t>(idx)] = entry.second;
    }
}

void VM::set_instance_attribute(AdCompiledInstance* inst, const std::string& name, Ad_Object* value) {
    if (inst == nullptr) {
        return;
    }
    int index = lookup_instance_field_index(inst, name);
    if (index < 0) {
        index = static_cast<int>(inst->fields.size());
        register_instance_field_name(inst, name, index);
    }
    ensure_instance_field_capacity(inst, index);
    inst->fields[static_cast<size_t>(index)] = value;
}

void VM::execute_import_source(const std::string& source) {
    Parser parser;
    Ad_AST_Program program;
    parser.Load(source);
    program.reset();
    parser.ParseProgram(program);

    Compiler import_compiler(gc);
    import_compiler.seed_global_symbols(global_names);
    import_compiler.compile(&program);
    Bytecode imported = import_compiler.getBytecode();

    for (size_t i = 0; i < imported.global_names.size(); ++i) {
        if (imported.global_names[i].empty()) {
            continue;
        }
        if (i >= global_names.size()) {
            global_names.resize(i + 1, "");
        }
        if (global_names[i].empty()) {
            global_names[i] = imported.global_names[i];
        }
    }
    if (globals.size() < global_names.size()) {
        globals.resize(global_names.size(), nullptr);
    }

    const int const_offset = static_cast<int>(constants.size());
    constants.insert(constants.end(), imported.constants.begin(), imported.constants.end());
    rebase_instruction_constants(imported.instructions, const_offset);
    for (Ad_Object* obj : imported.constants) {
        rebase_object_constants(obj, const_offset);
    }

    VM runner;
    runner.gc = gc;
    runner.constants = constants;
    runner.globals = globals;
    runner.global_names = global_names;
    runner.bootstrap_global_names = bootstrap_global_names;
    runner.warn_return_outside_function = false;
    runner.sp = 0;
    runner.frames_index = 0;
    runner.frames.clear();

    AdCompiledFunction* compiled_fn = new AdCompiledFunction();
    auto* instructions = new Instructions();
    instructions->bytes = imported.instructions.bytes;
    instructions->size = imported.instructions.size;
    compiled_fn->instructions = instructions;
    compiled_fn->num_locals = imported.main_locals;
    compiled_fn->local_names = imported.main_local_names;

    AdClosureObject* closure = new AdClosureObject();
    closure->fn = compiled_fn;
    vm_track(gc, closure);
    runner.push_frame(Frame(closure, -1, 0, nullptr));
    int import_locals = imported.main_locals;
    if (import_locals < 0) {
        import_locals = 0;
    }
    if (import_locals > runner.stackSize) {
        import_locals = runner.stackSize;
    }
    for (int i = 0; i < import_locals; ++i) {
        runner.stack[i] = nullptr;
    }
    runner.sp = import_locals;
    runner.run();
    globals = runner.globals;
}

struct AdVmSnapshot {
    std::vector<Frame> frames;
    int frames_index{0};
    std::vector<Ad_Object*> stack;
    int sp{0};
};

struct AdVmTaskState {
    std::shared_ptr<GarbageCollector> gc;
    std::vector<Ad_Object*> constants;
    std::vector<Ad_Object*> globals;
    std::vector<std::string> global_names;
    std::unordered_set<std::string> bootstrap_global_names;
    AdVmSnapshot snapshot;
    bool has_snapshot{false};
    bool started{false};
    Ad_Object* callee{nullptr};
    std::vector<Ad_Object*> args;
};

std::shared_ptr<GarbageCollector> make_vm_task_gc() {
    auto gc = std::shared_ptr<GarbageCollector>(new GarbageCollector(), [](GarbageCollector* raw) {
        if (raw == nullptr) {
            return;
        }
        raw->forceFreeObjects();
        delete raw;
    });
    gc->vmMidRunCollection = false;
    return gc;
}

void capture_vm_snapshot(AdVmTaskState* state, VM* vm) {
    state->snapshot.frames = vm->frames;
    state->snapshot.frames_index = vm->frames_index;
    state->snapshot.sp = vm->sp;
    state->snapshot.stack.clear();
    if (vm->sp > 0) {
        state->snapshot.stack.assign(vm->stack, vm->stack + vm->sp);
    }
    state->globals = vm->globals;
    state->has_snapshot = true;
}

void restore_vm_snapshot(AdVmTaskState* state, VM* vm) {
    vm->frames = state->snapshot.frames;
    vm->frames_index = state->snapshot.frames_index;
    vm->sp = state->snapshot.sp;
    for (int i = 0; i < vm->sp; ++i) {
        vm->stack[i] = state->snapshot.stack[static_cast<size_t>(i)];
    }
}

std::unique_ptr<VM> make_task_vm(AdVmTaskState* state) {
    auto vm = std::make_unique<VM>();
    vm->gc = state->gc.get();
    vm->constants = state->constants;
    vm->globals = state->globals;
    vm->global_names = state->global_names;
    vm->bootstrap_global_names = state->bootstrap_global_names;
    vm->warn_return_outside_function = false;
    return vm;
}

AdRunSliceResult vm_drive_task(const std::shared_ptr<AdVmTaskState>& state,
                               const std::shared_ptr<AdTaskHandle>& handle, size_t budget, bool resuming,
                               Ad_Object* pending, std::exception_ptr pending_error) {
    AdTaskExecutionContext ctx;
    ctx.task = handle;
    ctx.checkpoint_budget = budget == 0 ? 1 : budget;
    ctx.remaining_budget = ctx.checkpoint_budget;
    AdTaskExecutionContext* prev_ctx = ad_tls_task_ctx();
    VM* prev_vm = ad_current_vm();
    ad_tls_set_task_ctx(&ctx);
    std::unique_ptr<VM> vm = make_task_vm(state.get());
    ad_set_tls_current_vm(vm.get());
    AdRunSliceResult result;
    try {
        if (pending_error) {
            std::rethrow_exception(pending_error);
        }
        if (!state->started) {
            vm->push(state->callee);
            for (Ad_Object* arg : state->args) {
                vm->push(arg != nullptr ? arg : &NULLOBJECT);
            }
            g_vm_disable_async_spawn = true;
            vm->execute_call(static_cast<int>(state->args.size()));
            g_vm_disable_async_spawn = false;
            state->started = true;
        } else if (resuming && state->has_snapshot) {
            restore_vm_snapshot(state.get(), vm.get());
            vm->push(pending);
        }
        vm->run();
        Ad_Object* value = nullptr;
        if (vm->sp > 0) {
            value = vm->stack[vm->sp - 1];
        }
        result.status = AdRunSliceResult::Status::Completed;
        result.value = value;
        result.checkpoints = ctx.checkpoints;
    } catch (AdSuspendRequest& sr) {
        capture_vm_snapshot(state.get(), vm.get());
        result.status = AdRunSliceResult::Status::Suspended;
        result.suspend_kind = sr.kind;
        result.wake_at = sr.wake_at;
        result.join_target = std::move(sr.join_target);
        result.resume_continuation = sr.resume_cont ? std::move(sr.resume_cont) : [](Ad_Object* v) { return v; };
        result.checkpoints = ctx.checkpoints;
        ad_set_tls_current_vm(prev_vm);
        ad_tls_clear_task_ctx(prev_ctx);
        return result;
    } catch (...) {
        g_vm_disable_async_spawn = false;
        ad_set_tls_current_vm(prev_vm);
        ad_tls_clear_task_ctx(prev_ctx);
        throw;
    }
    g_vm_disable_async_spawn = false;
    ad_set_tls_current_vm(prev_vm);
    ad_tls_clear_task_ctx(prev_ctx);
    return result;
}

AdRunSliceResult ad_vm_resume_slice(const std::shared_ptr<AdTaskHandle>& handle, size_t budget,
                                    const std::function<Ad_Object*(Ad_Object*)>& resume_cont, Ad_Object* pending,
                                    std::exception_ptr pending_error) {
    (void)resume_cont;
    auto state = std::static_pointer_cast<AdVmTaskState>(handle->frontend_state);
    return vm_drive_task(state, handle, budget, true, pending, pending_error);
}

void VM::execute_spawn(int num_args) {
    int callee_index = sp - 1 - num_args;
    if (callee_index < 0) {
        std::cerr << "[ VM Error ] OP_SPAWN: stack underflow\n";
        return;
    }
    Ad_Object* callee = stack[callee_index];
    std::vector<Ad_Object*> args;
    args.reserve(static_cast<size_t>(num_args));
    for (int i = 0; i < num_args; ++i) {
        Ad_Object* arg = stack[callee_index + 1 + i];
        args.push_back(arg != nullptr ? arg : &NULLOBJECT);
    }
    sp = callee_index;

    if (callee == nullptr ||
        (callee->Type() != OBJ_CLOSURE && callee->Type() != OBJ_BOUND_METHOD)) {
        auto* err = new Ad_Error_Object("spawn() requires a user function");
        vm_track(gc, err);
        push(err);
        return;
    }

    auto sched = ad_global_task_scheduler();
    std::shared_ptr<AdTaskHandle> handle;
    if (sched) {
        auto state = std::make_shared<AdVmTaskState>();
        state->gc = make_vm_task_gc();
        state->constants = constants;
        state->globals = globals;
        state->global_names = global_names;
        state->bootstrap_global_names = bootstrap_global_names;
        state->callee = callee;
        state->args = std::move(args);
        handle = sched->submitPreemptible([state](const std::shared_ptr<AdTaskHandle>& task_handle, size_t budget) {
            task_handle->frontend_kind = AdTaskFrontendKind::Vm;
            task_handle->frontend_state = state;
            return vm_drive_task(state, task_handle, budget, false, nullptr, nullptr);
        });
        handle->kept_alive.push_back(callee);
        for (Ad_Object* arg : state->args) {
            handle->kept_alive.push_back(arg);
        }
    } else {
        VM* parent = this;
        handle = std::make_shared<AdTaskHandle>();
        auto prom = std::make_shared<std::promise<Ad_Object*>>();
        handle->future = prom->get_future();
        std::thread([parent, callee, args, prom]() mutable {
            try {
                g_vm_disable_async_spawn = true;
                Ad_Object* result = parent->invoke_callable(callee, args);
                g_vm_disable_async_spawn = false;
                prom->set_value(result);
            } catch (...) {
                try {
                    prom->set_exception(std::current_exception());
                } catch (...) {
                }
            }
        }).detach();
    }

    Ad_Task_Object* task = new Ad_Task_Object();
    task->handle = std::move(handle);
    vm_track(gc, task);
    push(task);
}

void VM::execute_await() {
    if (sp < 1) {
        std::cerr << "[ VM Error ] OP_AWAIT: stack underflow\n";
        return;
    }
    Ad_Object* inner = pop();
    if (inner == nullptr || inner->Type() != OBJ_TASK) {
        auto* err = new Ad_Error_Object("await requires a task (spawn result)");
        vm_track(gc, err);
        push(err);
        return;
    }
    try {
        Ad_Object* result = ad_task_join_handle(static_cast<Ad_Task_Object*>(inner)->handle, gc);
        push(result != nullptr ? result : &NULLOBJECT);
    } catch (const std::exception& ex) {
        auto* err = new Ad_Error_Object(std::string("await/join error: ") + ex.what());
        vm_track(gc, err);
        push(err);
    }
}

Ad_Object* VM::invoke_callable(Ad_Object* callee, const std::vector<Ad_Object*>& args) {
    if (callee == nullptr) {
        return &NULLOBJECT;
    }

    VM runner;
    runner.gc = gc;
    runner.constants = constants;
    runner.globals = globals;
    runner.global_names = global_names;
    runner.bootstrap_global_names = bootstrap_global_names;
    runner.warn_return_outside_function = false;
    runner.sp = 0;
    runner.frames_index = 0;
    runner.frames.clear();

    runner.push(callee);
    for (Ad_Object* arg : args) {
        runner.push(arg != nullptr ? arg : &NULLOBJECT);
    }
    runner.execute_call(static_cast<int>(args.size()));
    runner.run();
    if (runner.sp > 0 && runner.stack[runner.sp - 1] != nullptr) {
        return runner.stack[runner.sp - 1];
    }
    return &NULLOBJECT;
}

Ad_Object* VM::invoke_closure(AdClosureObject* closure, const std::vector<Ad_Object*>& args) {
    if (closure == nullptr || closure->fn == nullptr) {
        return &NULLOBJECT;
    }
    return invoke_callable(closure, args);
}
