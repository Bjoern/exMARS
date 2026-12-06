/*
 * =================================================================
 * python_mars.c
 *
 * (Corrected version: Fixes all known typos and build warnings)
 * =================================================================
 */

#include <Python.h>
#include "structmember.h"
#include <time.h>

#include "exhaust.h"
#include "sim.h"
#include "insn_help.h"
#include "match.h"

// --- External Function Declarations ---
extern int assemble_warrior(mars_t* mars, char* fName, warrior_struct* w);
extern int assemble_warrior_from_string(mars_t* mars, const char* redcode_string, warrior_struct* w);

// Python class cache
static PyObject *pWarriorClass = NULL;
static PyObject *pInstructionClass = NULL;


/*
 * =================================================================
 * Mars Python Type Definition
 * =================================================================
 */
/* A warrior converted once by Mars.load(); code == NULL marks a free slot. */
typedef struct {
    insn_t *code;
    u32_t len, start;
    int have_pin;
    u32_t pin;
} slot_t;

typedef struct {
    PyObject_HEAD
    mars_t *mars;
    slot_t *slots;
    int slot_cap;
} MarsObject;

/* pmars.c's tag for a warrior whose source declared PIN. */
#define PIN_APPEARED -2
/* Instruction.data ranges (Warrior.py's numbering): DAT..STP, F..I, $..}. */
#define N_OPCODES 18
#define N_MODIFIERS 7
#define N_MODES 8
/* Largest -F value pMARS accepts (MAXCORESIZE). */
#define MAX_FIXED_POSITION ((INT_MAX >> 1) + 1)


/*
 * Destructor
 */
static void
Mars_dealloc(MarsObject *self)
{
    if (self->mars) {
        sim_free_bufs(self->mars);
        self->mars = NULL;
    }
    if (self->slots) {
        int h;
        for (h = 0; h < self->slot_cap; h++) free(self->slots[h].code);
        free(self->slots);
        self->slots = NULL;
    }
    Py_TYPE(self)->tp_free((PyObject *) self);
}

/*
 * __new__
 */
static PyObject *
Mars_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    MarsObject *self;
    self = (MarsObject *) type->tp_alloc(type, 0);
    if (self != NULL) {
        self->mars = NULL;
        self->slots = NULL;
        self->slot_cap = 0;
    }
    return (PyObject *) self;
}

/*
 * __init__
 */
static int
Mars_init(MarsObject *self, PyObject *args, PyObject *kwds)
{
    int nWarriors, coreSize, cycles, maxProcesses, maxWarriorLen, minWarriorDistance;

    if (!PyArg_ParseTuple(args, "iiiiii",
                          &nWarriors,
                          &coreSize,
                          &cycles,
                          &maxProcesses,
                          &maxWarriorLen,
                          &minWarriorDistance)) {
        return -1;
    }
    
    self->mars = (mars_t*)malloc(sizeof(mars_t));
    if (self->mars == NULL) {
        PyErr_SetString(PyExc_MemoryError, "Failed to allocate mars_t");
        return -1;
    }
    memset(self->mars, 0, sizeof(mars_t));
    self->mars->earlyExit = 1;
        
    self->mars->seed = rng((s32_t)time(0)*0x1d872b41);
    self->mars->rounds = 1;
    self->mars->cycles = cycles;
    self->mars->coresize = coreSize;
    self->mars->processes = maxProcesses;
    self->mars->maxWarriorLength = maxWarriorLen;
    self->mars->minsep = minWarriorDistance;
    self->mars->nWarriors = nWarriors;
    
    self->mars->errorcode = SUCCESS;
    self->mars->errorlevel = WARNING;
    self->mars->saveOper = 0;
    
    {
        const char *fixed_error = sim_fixed_settings_error(self->mars);
        if (fixed_error) {
            PyErr_SetString(PyExc_ValueError, fixed_error);
            free(self->mars);
            self->mars = NULL;
            return -1;
        }
    }
    if (!sim_alloc_bufs(self->mars)) {
        free(self->mars);
        self->mars = NULL;
        PyErr_SetString(PyExc_MemoryError, "sim_alloc_bufs failed");
        return -1;
    }
    
    self->mars->errmsg[0] = '\0';

    return 0;
}

/*
 * =================================================================
 * Helper function to get Warrior/Instruction classes
 * =================================================================
 */
static int
import_warrior_classes(void)
{
    PyObject *pWarriorModule;

    if (pWarriorClass && pInstructionClass) {
        return 0; // Already imported
    }

    pWarriorModule = PyImport_ImportModule("Warrior");
    if (pWarriorModule == NULL) {
        PyErr_SetString(PyExc_ImportError, "Failed to import 'Warrior.py'. Make sure it's in your PYTHONPATH.");
        return -1;
    }

    pWarriorClass = PyObject_GetAttrString(pWarriorModule, "Warrior");
    if (pWarriorClass == NULL) {
        PyErr_SetString(PyExc_ImportError, "Failed to find 'Warrior' class in Warrior.py");
        Py_DECREF(pWarriorModule);
        return -1;
    }

    pInstructionClass = PyObject_GetAttrString(pWarriorModule, "Instruction");
    if (pInstructionClass == NULL) {
        PyErr_SetString(PyExc_ImportError, "Failed to find 'Instruction' class in Warrior.py");
        Py_DECREF(pWarriorModule);
        Py_DECREF(pWarriorClass);
        return -1;
    }

    Py_DECREF(pWarriorModule);
    return 0;
}


/*
 * =================================================================
 * Mars Methods
 * =================================================================
 */

// Helper: sets obj.name = value and releases the new reference to value, which
// PyObject_SetAttrString does not take over. Returns -1 with an exception set on failure.
static int
set_new_attr(PyObject *obj, const char *name, PyObject *value)
{
    int result;
    if (value == NULL) return -1;
    result = PyObject_SetAttrString(obj, name, value);
    Py_DECREF(value);
    return result;
}

// Helper: a str from text in the warrior's comments; bytes that are not UTF-8
// (old warriors are often Latin-1) become U+FFFD instead of failing the parse.
static PyObject*
text_from_c(const char *s)
{
    return PyUnicode_DecodeUTF8(s ? s : "", (Py_ssize_t) strlen(s ? s : ""), "replace");
}

// Helper: Converts a C warrior_struct into a Python Warrior object.
static PyObject*
create_python_warrior_from_c_struct(mars_t* mars, warrior_struct* w, const char* fileName)
{
    PyObject *pWarrior, *pInstructions, *pInstruction, *pArgs;
    PyObject *pAddrA, *pAddrB; // Temporary objects for strings
    int i;

    pWarrior = PyObject_CallObject(pWarriorClass, NULL);
    if (pWarrior == NULL) return NULL;

    if (set_new_attr(pWarrior, "name", text_from_c(w->name)) < 0 ||
        set_new_attr(pWarrior, "authorName", text_from_c(w->authorName)) < 0 ||
        set_new_attr(pWarrior, "startPos", PyLong_FromLong(w->offset)) < 0 ||
        set_new_attr(pWarrior, "fileName", text_from_c(fileName)) < 0 ||
        (w->pSpaceIndex == PIN_APPEARED &&
         set_new_attr(pWarrior, "pin", PyLong_FromLong(w->pSpaceIDNumber)) < 0)) {
        Py_DECREF(pWarrior);
        return NULL;
    }

    pInstructions = PyList_New(0);
    if (pInstructions == NULL) {
        Py_DECREF(pWarrior);
        return NULL;
    }

    for (i=0; i < w->instLen; ++i) {
        mem_struct* cell = w->instBank + i;
        FIELD_T opcode = ((FIELD_T) (cell->opcode & 0xf8)) >> 3;
        FIELD_T modifier = (cell->opcode & 0x07);
        char replaceOpname[5];

        if (opcode == CMP) {
            sprintf(replaceOpname, "%s", opname[SEQ]);
        }
        else {
            sprintf(replaceOpname, "%s", opname[opcode]);
        }
        
        pAddrA = PyUnicode_FromFormat("%c", PM_INDIR_A(cell->A_mode) ? addr_sym[INDIR_A_TO_SYM(cell->A_mode)] : addr_sym[cell->A_mode]);
        pAddrB = PyUnicode_FromFormat("%c", PM_INDIR_A(cell->B_mode) ? addr_sym[INDIR_A_TO_SYM(cell->B_mode)] : addr_sym[cell->B_mode]);

        // Format: (string, string, PyObject, int, PyObject, int)
        pArgs = Py_BuildValue("(ssOiOi)",
                replaceOpname,
                modname[modifier],
                pAddrA,
                cell->A_value,
                pAddrB,
                cell->B_value);
        
        Py_DECREF(pAddrA);
        Py_DECREF(pAddrB);

        if (pArgs == NULL) { // Py_BuildValue failed
            Py_DECREF(pWarrior);
            Py_DECREF(pInstructions);
            return NULL;
        }
        
        pInstruction = PyObject_CallObject(pInstructionClass, pArgs);
        Py_DECREF(pArgs);
        
        if (pInstruction == NULL) {
            Py_DECREF(pWarrior);
            Py_DECREF(pInstructions);
            return NULL;
        }

        if (PyList_Append(pInstructions, pInstruction) < 0) {
            Py_DECREF(pInstruction);
            Py_DECREF(pWarrior);
            Py_DECREF(pInstructions);
            return NULL;
        }
        Py_DECREF(pInstruction);
    }

    if (set_new_attr(pWarrior, "instructions", pInstructions) < 0) {
        Py_DECREF(pWarrior);
        return NULL;
    }

    return pWarrior;
}


// Helper: frees a warrior_struct the assembler filled (fully or after an error).
static void
free_c_warrior(warrior_struct *w)
{
    FREE(w->name);
    FREE(w->version);
    FREE(w->date);
    FREE(w->authorName);
    FREE(w->instBank);
    FREE(w);
}

// Helper: raises the exception for a failed assembly. The assembler returns
// PARSEERR (3) for code that does not assemble, also after too many errors,
// MEMERR (-2) when memory ran out and SERIOUS (-1) for an internal error.
static PyObject*
raise_assembly_error(mars_t *mars, int code)
{
    size_t n = strlen(mars->errmsg);
    while (n && (mars->errmsg[n - 1] == '\n' || mars->errmsg[n - 1] == ' ')) mars->errmsg[--n] = '\0';
    if (code == -2)
        PyErr_SetString(PyExc_MemoryError, n ? mars->errmsg : "out of memory while assembling");
    else if (code < 0)
        PyErr_SetString(PyExc_RuntimeError, n ? mars->errmsg : "internal assembler error");
    else
        PyErr_SetString(PyExc_ValueError, n ? mars->errmsg : "warrior does not assemble");
    return NULL;
}


/*
 * Mars.parse_file(filename)
 */
static PyObject *
Mars_parse_file(MarsObject *self, PyObject *args)
{
    warrior_struct* w;
    mars_t* mars = self->mars;
    PyObject *pWarrior;
    char* fileName;
    int code;

    if (!PyArg_ParseTuple(args, "s", &fileName)) {
        return NULL;
    }

    if (import_warrior_classes() != 0) {
        return NULL;
    }

    w = (warrior_struct*)MALLOC(sizeof(warrior_struct));
    if (w == NULL) return PyErr_NoMemory();
    memset(w, 0, sizeof(warrior_struct));
    
    code = assemble_warrior(mars, fileName, w);
    pWarrior = code ? NULL : create_python_warrior_from_c_struct(mars, w, fileName);
    free_c_warrior(w);
    if (code) return raise_assembly_error(mars, code);
    return pWarrior;
}


/*
 * Mars.parse_string(redcode_string)
 */
static PyObject *
Mars_parse_string(MarsObject *self, PyObject *args)
{
    warrior_struct* w;
    mars_t* mars = self->mars;
    const char* redcodeString;
    PyObject *pWarrior;
    int code;

    if (!PyArg_ParseTuple(args, "s", &redcodeString)) {
        return NULL; 
    }

    if (import_warrior_classes() != 0) {
        return NULL;
    }
    
    w = (warrior_struct*)MALLOC(sizeof(warrior_struct));
    if (w == NULL) return PyErr_NoMemory();
    memset(w, 0, sizeof(warrior_struct));
    
    code = assemble_warrior_from_string(mars, redcodeString, w);
    pWarrior = code ? NULL : create_python_warrior_from_c_struct(mars, w, "from_string");
    free_c_warrior(w);
    if (code) return raise_assembly_error(mars, code);
    return pWarrior;
}


/*
 * Warrior conversion: Python Warrior object -> warrior_t (code buffer of
 * maxWarriorLength instructions). Returns 0, or -1 with an exception set.
 */
static int
convert_warrior(mars_t *mars, PyObject *pWarrior, int i, warrior_t *warrior)
{
    insn_t* in = NULL;
    PyObject *pInstructionsArray, *pStartPos, *pInstruction, *pDataArray;
    int j;

    pInstructionsArray = PyObject_GetAttrString(pWarrior, "instructions");
    pStartPos = PyObject_GetAttrString(pWarrior, "startPos");

    if (!pInstructionsArray || !PyList_Check(pInstructionsArray)) {
        Py_XDECREF(pInstructionsArray);
        Py_XDECREF(pStartPos);
        PyErr_SetString(PyExc_TypeError, "warrior.instructions must be a list.");
        return -1;
    }
    if (!pStartPos || !PyLong_Check(pStartPos)) {
        Py_XDECREF(pStartPos);
        Py_DECREF(pInstructionsArray);
        PyErr_SetString(PyExc_TypeError, "warrior.startPos must be an integer.");
        return -1;
    }

    {
        /* warrior->code holds maxWarriorLength instructions: check before copying. */
        Py_ssize_t count = PyList_Size(pInstructionsArray);
        long start = PyLong_AsLong(pStartPos);
        Py_DECREF(pStartPos);
        if (count < 1 || count > (Py_ssize_t) mars->maxWarriorLength) {
            Py_DECREF(pInstructionsArray);
            PyErr_Format(PyExc_ValueError, "warrior %d has %zd instructions; it must have 1..%u.",
                         i, count, (unsigned) mars->maxWarriorLength);
            return -1;
        }
        if (start < 0 || start >= count) {
            Py_DECREF(pInstructionsArray);
            if (!PyErr_Occurred())
                PyErr_Format(PyExc_ValueError, "warrior %d: startPos must be 0..%zd.", i, count - 1);
            return -1;
        }
        warrior->start = (u32_t) start;
        warrior->len = (u32_t) count;
    }
    in = warrior->code;

    /* warrior.pin: None (or absent) for no PIN; equal PINs share P-space. */
    warrior->have_pin = 0;
    if (PyObject_HasAttrString(pWarrior, "pin")) {
        PyObject *pPin = PyObject_GetAttrString(pWarrior, "pin");
        if (pPin && pPin != Py_None) {
            long pin = PyLong_AsLong(pPin);
            if (pin == -1 && PyErr_Occurred()) {
                Py_DECREF(pPin);
                Py_DECREF(pInstructionsArray);
                PyErr_SetString(PyExc_TypeError, "warrior.pin must be an integer or None.");
                return -1;
            }
            warrior->have_pin = 1;
            warrior->pin = (u32_t)pin;
        }
        Py_XDECREF(pPin);
    }

    for (j = 0; (u32_t)j < warrior->len; ++j) {
        int op, m, ma, mb;
        int flags = 0;
        long tmp;

        pInstruction = PyList_GetItem(pInstructionsArray, j);
        pDataArray = PyObject_GetAttrString(pInstruction, "data");

        if (!pDataArray || !PyList_Check(pDataArray) || PyList_Size(pDataArray) != 6) {
            PyErr_SetString(PyExc_TypeError, "instruction.data must be a list of 6 integers.");
            Py_DECREF(pInstructionsArray);
            Py_XDECREF(pDataArray);
            return -1;
        }

        if ((u32_t)j == warrior->start) flags |= fl_START;

        op  = (int)PyLong_AsLong(PyList_GetItem(pDataArray, 0));
        m   = (int)PyLong_AsLong(PyList_GetItem(pDataArray, 1));
        ma  = (int)PyLong_AsLong(PyList_GetItem(pDataArray, 2));
        tmp = PyLong_AsLong(PyList_GetItem(pDataArray, 3));
        in->a = MODS(tmp, mars->coresize);

        mb  = (int)PyLong_AsLong(PyList_GetItem(pDataArray, 4));
        tmp = PyLong_AsLong(PyList_GetItem(pDataArray, 5));
        in->b = MODS(tmp, mars->coresize);

        /* Numbering of Warrior.py: 18 opcodes, 7 modifiers, 8 addressing modes. */
        if (PyErr_Occurred() || op < 0 || op >= N_OPCODES || m < 0 || m >= N_MODIFIERS ||
            ma < 0 || ma >= N_MODES || mb < 0 || mb >= N_MODES) {
            Py_DECREF(pDataArray);
            Py_DECREF(pInstructionsArray);
            PyErr_Clear();
            PyErr_Format(PyExc_ValueError, "warrior %d, instruction %d: data must be integers "
                         "(opcode 0..17, modifier 0..6, modes 0..7, two fields).", i, j);
            return -1;
        }

        in->in = (flags << flPOS) | OP( op, m, ma, mb );
        ++in;

        Py_DECREF(pDataArray);
    }
    Py_DECREF(pInstructionsArray);
    return 0;
}

/* The slot of handle h, or NULL with an exception set. */
static slot_t *
get_slot(MarsObject *self, PyObject *pHandle)
{
    long h = PyLong_AsLong(pHandle);
    if (h == -1 && PyErr_Occurred()) return NULL;
    if (h < 0 || h >= self->slot_cap || !self->slots[h].code) {
        PyErr_Format(PyExc_ValueError, "unknown warrior handle %ld", h);
        return NULL;
    }
    return &self->slots[h];
}

/*
 * Mars.load(warrior) -> handle: converts the warrior once; fight() then takes
 * the handle in its place and copies the converted code instead.
 */
static PyObject *
Mars_load(MarsObject *self, PyObject *args)
{
    PyObject *pWarrior;
    slot_t *slot;
    warrior_t w;
    int h;

    if (!PyArg_ParseTuple(args, "O", &pWarrior)) return NULL;
    for (h = 0; h < self->slot_cap && self->slots[h].code; h++) {}
    if (h == self->slot_cap) {
        int cap = self->slot_cap ? 2 * self->slot_cap : 64, k;
        slot_t *grown = (slot_t *)realloc(self->slots, sizeof(slot_t) * cap);
        if (!grown) return PyErr_NoMemory();
        for (k = self->slot_cap; k < cap; k++) grown[k].code = NULL;
        self->slots = grown;
        self->slot_cap = cap;
    }
    slot = &self->slots[h];
    memset(&w, 0, sizeof w);
    w.code = (insn_t *)malloc(sizeof(insn_t) * self->mars->maxWarriorLength);
    if (!w.code) return PyErr_NoMemory();
    if (convert_warrior(self->mars, pWarrior, 0, &w) < 0) {
        free(w.code);
        return NULL;
    }
    slot->code = w.code;
    slot->len = w.len;
    slot->start = w.start;
    slot->have_pin = w.have_pin;
    slot->pin = w.pin;
    return PyLong_FromLong(h);
}

/*
 * Mars.unload(handle)
 */
static PyObject *
Mars_unload(MarsObject *self, PyObject *args)
{
    PyObject *pHandle;
    slot_t *slot;
    if (!PyArg_ParseTuple(args, "O", &pHandle)) return NULL;
    slot = get_slot(self, pHandle);
    if (!slot) return NULL;
    free(slot->code);
    slot->code = NULL;
    Py_RETURN_NONE;
}

/*
 * Mars.fight(*warriors): Warrior objects or handles from load().
 */
static PyObject *
Mars_fight(MarsObject *self, PyObject *args)
{
    int i, status;
    mars_t* mars = self->mars;
    int nWarriors = PyTuple_Size(args);

    if ((u32_t)nWarriors != mars->nWarriors) {
        PyErr_Format(PyExc_ValueError, "You have to supply %d warriors instead of %d.", mars->nWarriors, nWarriors);
        return NULL;
    }

    for (i = 0; i < nWarriors; ++i) {
        warrior_t* warrior = &(mars->warriors[i]);
        PyObject *pWarrior = PyTuple_GetItem(args, i);
        if (PyLong_Check(pWarrior)) {
            slot_t *slot = get_slot(self, pWarrior);
            if (!slot) return NULL;
            memcpy(warrior->code, slot->code, sizeof(insn_t) * slot->len);
            warrior->len = slot->len;
            warrior->start = slot->start;
            warrior->have_pin = slot->have_pin;
            warrior->pin = slot->pin;
        } else if (convert_warrior(mars, pWarrior, i, warrior) < 0) {
            return NULL;
        }
    }

    status = mars_match(mars);
    if (status == MATCH_E_MEMORY) return PyErr_NoMemory();
    if (status != MATCH_OK) {
        PyErr_SetString(PyExc_ValueError, mars->errmsg);
        return NULL;
    }

    Py_INCREF(self);
    return (PyObject *)self;
}

/*
 * Mars.solo_trace(warrior, cycles=None) -> dict of solo execution metrics.
 * Accepts a Warrior object or a handle from load(). Does not alter mars.rounds/cycles/results.
 */
static PyObject *
Mars_solo_trace(MarsObject *self, PyObject *args, PyObject *kwds)
{
    static char *kwlist[] = {"warrior", "cycles", NULL};
    PyObject *pWarrior = NULL;
    PyObject *pCycles = Py_None;
    mars_t *mars = self->mars;
    warrior_t *warrior = &(mars->warriors[0]);
    u32_t max_cycles = mars->cycles;
    sim_trace_t tr;
    int status;

    if (!PyArg_ParseTupleAndKeywords(args, kwds, "O|O", kwlist, &pWarrior, &pCycles)) {
        return NULL;
    }
    if (pCycles != Py_None) {
        long c = PyLong_AsLong(pCycles);
        if (c == -1 && PyErr_Occurred()) return NULL;
        if (c < 0) {
            PyErr_SetString(PyExc_ValueError, "cycles must be >= 0");
            return NULL;
        }
        max_cycles = (u32_t)c;
    }
    if (PyLong_Check(pWarrior)) {
        slot_t *slot = get_slot(self, pWarrior);
        if (!slot) return NULL;
        memcpy(warrior->code, slot->code, sizeof(insn_t) * slot->len);
        warrior->len = slot->len;
        warrior->start = slot->start;
        warrior->have_pin = slot->have_pin;
        warrior->pin = slot->pin;
    } else if (convert_warrior(mars, pWarrior, 0, warrior) < 0) {
        return NULL;
    }

    status = sim_solo_trace(mars, warrior, max_cycles, &tr);
    if (status == -2) return PyErr_NoMemory();
    if (status != 0) {
        PyErr_SetString(PyExc_ValueError, mars->errmsg);
        return NULL;
    }

    return Py_BuildValue(
        "{s:k,s:O,s:k,s:k,s:k,s:k,s:k,s:k,s:k,s:k,s:k,s:k,s:k,s:k,s:k}",
        "cycles", (unsigned long)tr.cycles_run,
        "alive", tr.alive ? Py_True : Py_False,
        "end_procs", (unsigned long)tr.end_procs,
        "max_procs", (unsigned long)tr.max_procs,
        "splits", (unsigned long)tr.splits,
        "unique_exec", (unsigned long)tr.unique_exec,
        "unique_reads", (unsigned long)tr.unique_reads,
        "unique_writes", (unsigned long)tr.unique_writes,
        "unique_incdec", (unsigned long)tr.unique_incdec,
        "external_writes", (unsigned long)tr.external_writes,
        "total_writes", (unsigned long)tr.total_writes,
        "write_span", (unsigned long)tr.write_span,
        "read_span", (unsigned long)tr.read_span,
        "exec_span", (unsigned long)tr.exec_span,
        "active_span", (unsigned long)tr.active_span
    );
}

/*
 * Mars.results_str()
 */
static PyObject *
mars_results_str(MarsObject *self)
{
    char str[32];
    mars_t* mars = self->mars;
    PyObject *rStr, *pTempStr;

    if (mars->nWarriors == 2 && !mars->isMultiWarriorOutput) {
        sprintf(str, "%ld %ld\n", mars->results[0*(mars->nWarriors+1) + 1], mars->results[0*(mars->nWarriors+1) + 2]);
        rStr = PyUnicode_FromString(str);
        
        sprintf(str, "%ld %ld\n", mars->results[1*(mars->nWarriors+1) + 1], mars->results[1*(mars->nWarriors+1) + 2]);
        pTempStr = PyUnicode_FromString(str);
        PyUnicode_AppendAndDel(&rStr, pTempStr);
    } else {
        int i;
        rStr = PyUnicode_FromString("");
        for (i=0; (u32_t)i<mars->nWarriors; i++) {
            int j;
            for (j=1; (u32_t)j<=mars->nWarriors; j++) {                
                sprintf(str, "%ld ", mars->results[i*(mars->nWarriors+1) + j]);
                pTempStr = PyUnicode_FromString(str);
                PyUnicode_AppendAndDel(&rStr, pTempStr);
            }
            sprintf(str, "%ld\n", mars->results[i*(mars->nWarriors+1) + 0]);
            
            // *** THIS IS THE FIX ***
            // Was: pTempStr = PyUnicode_FromString(.str);
            // Now: pTempStr = PyUnicode_FromString(str);
            pTempStr = PyUnicode_FromString(str);
            PyUnicode_AppendAndDel(&rStr, pTempStr);
        }
    }
    return rStr;
}

/*
 * Mars.wins(warrior_nr, survived_count)
 */
static PyObject *
mars_results_wins(MarsObject *self, PyObject *args) {
    int warriorNr, survivedCount;
    mars_t* mars = self->mars;
    
    if (!PyArg_ParseTuple(args, "ii", &warriorNr, &survivedCount)) {
        return NULL;
    }

    if (warriorNr < 0 || (u32_t)warriorNr >= mars->nWarriors) {
        PyErr_Format(PyExc_IndexError, "warrior nr has to be within range [0, %d], but it is %d.", mars->nWarriors-1, warriorNr);
        return NULL;
    }
    if (survivedCount < 1 || (u32_t)survivedCount > mars->nWarriors) {
        PyErr_Format(PyExc_ValueError, "survived counter has to be within range [1, %d], but it is %d.", mars->nWarriors, survivedCount);
        return NULL;
    }

    return PyLong_FromLong(mars->results[warriorNr*(mars->nWarriors+1) + survivedCount]);
}

/*
 * Mars.losses(warrior_nr)
 */
static PyObject *
mars_results_losses(MarsObject *self, PyObject *args) {
    int warriorNr;
    mars_t* mars = self->mars;

    if (!PyArg_ParseTuple(args, "i", &warriorNr)) {
        return NULL;
    }
    
    if (warriorNr < 0 || (u32_t)warriorNr >= mars->nWarriors) {
        PyErr_Format(PyExc_IndexError, "warrior nr has to be within range [0, %d], but it is %d.", mars->nWarriors-1, warriorNr);
        return NULL;
    }
    
    return PyLong_FromLong(mars->results[warriorNr*(mars->nWarriors+1) + 0]);
}

/*
 * Mars.scores()
 */
static PyObject *
mars_scores(MarsObject *self, PyObject *Py_UNUSED(args))
{
    PyObject *rScores;
    mars_t* mars = self->mars;
    int i, survivors;
    unsigned long score;

    rScores = PyList_New(mars->nWarriors);
    if (rScores == NULL) return NULL;

    for (i = 0; (u32_t)i < mars->nWarriors; ++i) {
        score = 0;
        for (survivors = 1; (u32_t)survivors <= mars->nWarriors; ++survivors) {
            score += (long)(mars->results[i*(mars->nWarriors+1) + survivors]) * (long)((mars->nWarriors*mars->nWarriors-1)/survivors);
        }
        PyList_SetItem(rScores, i, PyLong_FromUnsignedLong(score));
    }
    return rScores;
}


/*
 * =================================================================
 * Mars Properties (Getters/Setters)
 * =================================================================
 */

static PyObject *
Mars_get_rounds(MarsObject *self, void *closure)
{
    return PyLong_FromLong(self->mars->rounds);
}

static int
Mars_set_rounds(MarsObject *self, PyObject *value, void *closure)
{
    if (value == NULL) {
        PyErr_SetString(PyExc_TypeError, "Cannot delete the rounds attribute");
        return -1;
    }
    long rounds = PyLong_AsLong(value);
    if (PyErr_Occurred()) {
        PyErr_SetString(PyExc_TypeError, "The rounds attribute must be an integer");
        return -1;
    }
    self->mars->rounds = (u32_t)rounds;
    return 0;
}

static PyObject * Mars_get_coresize(MarsObject *self, void *closure) { return PyLong_FromLong(self->mars->coresize); }
static PyObject * Mars_get_early_exit(MarsObject *self, void *closure) {
    return PyBool_FromLong(self->mars->earlyExit);
}
static int Mars_set_early_exit(MarsObject *self, PyObject *value, void *closure) {
    int enabled;
    if (value == NULL) {
        PyErr_SetString(PyExc_TypeError, "Cannot delete the early_exit attribute");
        return -1;
    }
    enabled = PyObject_IsTrue(value);
    if (enabled < 0) return -1;
    self->mars->earlyExit = enabled;
    return 0;
}
static PyObject * Mars_get_icws88(MarsObject *self, void *closure) {
    return PyBool_FromLong(self->mars->SWITCH_8);
}
static int Mars_set_icws88(MarsObject *self, PyObject *value, void *closure) {
    int enabled;
    if (value == NULL) {
        PyErr_SetString(PyExc_TypeError, "Cannot delete the icws88 attribute");
        return -1;
    }
    enabled = PyObject_IsTrue(value);
    if (enabled < 0) return -1;
    self->mars->SWITCH_8 = enabled;
    return 0;
}
static PyObject * Mars_get_fixed_position(MarsObject *self, void *closure) {
    return PyLong_FromLong(self->mars->fixedPosition);
}
static int Mars_set_fixed_position(MarsObject *self, PyObject *value, void *closure) {
    long position;
    if (value == NULL) {
        PyErr_SetString(PyExc_TypeError, "Cannot delete the fixed_position attribute");
        return -1;
    }
    position = PyLong_AsLong(value);
    if (position == -1 && PyErr_Occurred()) return -1;
    if (position != 0 && (position < (long)self->mars->minsep || position > MAX_FIXED_POSITION)) {
        PyErr_Format(PyExc_ValueError, "fixed_position must be 0 or %lu..%d, like pMARS -F",
                     (unsigned long)self->mars->minsep, MAX_FIXED_POSITION);
        return -1;
    }
    self->mars->fixedPosition = (int)position;
    return 0;
}
static PyObject * Mars_get_permutate(MarsObject *self, void *closure) {
    return PyBool_FromLong(self->mars->permutate);
}
static int Mars_set_permutate(MarsObject *self, PyObject *value, void *closure) {
    int enabled;
    if (value == NULL) {
        PyErr_SetString(PyExc_TypeError, "Cannot delete the permutate attribute");
        return -1;
    }
    enabled = PyObject_IsTrue(value);
    if (enabled < 0) return -1;
    if (enabled && self->mars->nWarriors != 2) {
        PyErr_SetString(PyExc_ValueError, "permutate needs exactly two warriors, like pMARS -P");
        return -1;
    }
    self->mars->permutate = enabled;
    return 0;
}
static PyObject * Mars_get_permutations(MarsObject *self, void *closure) {
    return PyLong_FromUnsignedLong(mars_permutations(self->mars));
}
static PyObject * Mars_get_cycles(MarsObject *self, void *closure) { return PyLong_FromLong(self->mars->cycles); }
static PyObject * Mars_get_processes(MarsObject *self, void *closure) { return PyLong_FromLong(self->mars->processes); }
static PyObject * Mars_get_length(MarsObject *self, void *closure) { return PyLong_FromLong(self->mars->maxWarriorLength); }
static PyObject * Mars_get_distance(MarsObject *self, void *closure) { return PyLong_FromLong(self->mars->minsep); }
static PyObject * Mars_get_warriors(MarsObject *self, void *closure) { return PyLong_FromLong(self->mars->nWarriors); }

// Define the properties
static PyGetSetDef Mars_getseters[] = {
    {"rounds", (getter)Mars_get_rounds, (setter)Mars_set_rounds, "Number of rounds to fight", NULL},
    {"early_exit", (getter)Mars_get_early_exit, (setter)Mars_set_early_exit,
     "Allow proven early ties (default True); preserves results/P-space, not final core/queues", NULL},
    {"icws88", (getter)Mars_get_icws88, (setter)Mars_set_icws88,
     "Enforce ICWS'88 rules in parse()/parse_string(), like pMARS -8 (default False); "
     "warriors parsed earlier are not checked again", NULL},
    {"fixed_position", (getter)Mars_get_fixed_position, (setter)Mars_set_fixed_position,
     "Placement seed like the CLI's -F (0 = random, default); every fight() then repeats pMARS's placements", NULL},
    {"permutate", (getter)Mars_get_permutate, (setter)Mars_set_permutate,
     "pMARS -P (two warriors): each round a not yet used (position, starting warrior) pair; "
     "rounds = permutations plays every pair once, in pMARS's order for the same fixed_position", NULL},
    {"permutations", (getter)Mars_get_permutations, NULL,
     "Rounds that play every placement in both starting orders once (pMARS -P's default)", NULL},
    {"coresize", (getter)Mars_get_coresize, NULL, "Size of core memory", NULL},
    {"cycles", (getter)Mars_get_cycles, NULL, "Max cycles per round", NULL},
    {"max_processes", (getter)Mars_get_processes, NULL, "Max processes per warrior", NULL},
    {"max_length", (getter)Mars_get_length, NULL, "Max warrior length", NULL},
    {"min_distance", (getter)Mars_get_distance, NULL, "Min distance between warriors", NULL},
    {"warriors", (getter)Mars_get_warriors, NULL, "Number of warriors", NULL},
    {NULL}  /* Sentinel */
};


/*
 * =================================================================
 * Mars Method Definitions
 * =================================================================
 */
static PyMethodDef Mars_methods[] = {
    {"parse_file", (PyCFunction) Mars_parse_file, METH_VARARGS,
     "Parses a Redcode warrior file and returns a Warrior object."},
    {"parse_string", (PyCFunction) Mars_parse_string, METH_VARARGS,
     "Parses a Redcode warrior from a string and returns a Warrior object."},
    {"fight", (PyCFunction) Mars_fight, METH_VARARGS,
     "fight(*warriors): one match of self.rounds rounds, starting from fresh P-space. "
     "Each warrior is a Warrior object or a handle from load()."},
    {"solo_trace", (PyCFunction) Mars_solo_trace, METH_VARARGS | METH_KEYWORDS,
     "solo_trace(warrior, cycles=None) -> dict: run one warrior alone for up to cycles steps "
     "and return survival, process counts, and core read/write/incdec spread metrics."},
    {"load", (PyCFunction) Mars_load, METH_VARARGS,
     "load(warrior) -> handle: converts the warrior once, for fight() to reuse."},
    {"unload", (PyCFunction) Mars_unload, METH_VARARGS,
     "unload(handle): frees a handle from load()."},
    {"results_str", (PyCFunction) mars_results_str, METH_NOARGS,
     "Returns the fight results as a string."},
    {"wins", (PyCFunction) mars_results_wins, METH_VARARGS,
     "wins(warrior_nr, survived_count) - Get win count."},
    {"losses", (PyCFunction) mars_results_losses, METH_VARARGS,
     "losses(warrior_nr) - Get loss count."},
    {"scores", (PyCFunction) mars_scores, METH_NOARGS,
     "Calculates and returns a list of scores for all warriors."},
    {NULL}  /* Sentinel */
};


/*
 * =================================================================
 * Mars Type Object
 * =================================================================
 */
static PyTypeObject MarsType = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name = "Mars.Mars",
    .tp_doc = "pMARS Corewar Simulator",
    .tp_basicsize = sizeof(MarsObject),
    .tp_itemsize = 0,
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE,
    .tp_new = Mars_new,
    .tp_init = (initproc) Mars_init,
    .tp_dealloc = (destructor) Mars_dealloc,
    .tp_methods = Mars_methods,
    .tp_getset = Mars_getseters,
};


/*
 * =================================================================
 * Module Definition
 * =================================================================
 */

// Module-level methods (for standard() and tiny())
static PyObject *
Mars_standard(PyObject *self, PyObject *args)
{
    PyObject *nWarriors;
    if (!PyArg_ParseTuple(args, "O!", &PyLong_Type, &nWarriors)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be an integer");
        return NULL;
    }

    PyObject *init_args = Py_BuildValue("(Oiiiii)",
        nWarriors, 8000, 80000, 8000, 100, 100);
    
    PyObject *mars_instance = PyObject_CallObject((PyObject *)&MarsType, init_args);
    Py_DECREF(init_args);
    return mars_instance;
}

static PyObject *
Mars_tiny(PyObject *self, PyObject *args)
{
    PyObject *nWarriors;
    if (!PyArg_ParseTuple(args, "O!", &PyLong_Type, &nWarriors)) {
        PyErr_SetString(PyExc_TypeError, "Argument must be an integer");
        return NULL;
    }
    
    PyObject *init_args = Py_BuildValue("(Oiiiii)",
        nWarriors, 800, 8000, 800, 20, 20);
    
    PyObject *mars_instance = PyObject_CallObject((PyObject *)&MarsType, init_args);
    Py_DECREF(init_args);
    return mars_instance;
}


static PyMethodDef MarsModule_methods[] = {
    {"standard", Mars_standard, METH_VARARGS,
     "Creates a Mars instance with standard 8000-core settings."},
    {"tiny", Mars_tiny, METH_VARARGS,
     "Creates a Mars instance with tiny 800-core settings."},
    {NULL, NULL, 0, NULL}
};


static struct PyModuleDef marsmodule = {
    PyModuleDef_HEAD_INIT,
    .m_name = "Mars",
    .m_doc = "Python interface for the pMARS Corewar simulator.",
    .m_size = -1,
    .m_methods = MarsModule_methods,
};


/*
 * =================================================================
 * Module Initialization Function
 * =================================================================
 */
PyMODINIT_FUNC
PyInit_Mars(void)
{
    PyObject *m;
    if (PyType_Ready(&MarsType) < 0)
        return NULL;

    m = PyModule_Create(&marsmodule);
    if (m == NULL)
        return NULL;

    Py_INCREF(&MarsType);
    if (PyModule_AddObject(m, "Mars", (PyObject *) &MarsType) < 0) {
        Py_DECREF(&MarsType);
        Py_DECREF(m);
        return NULL;
    }

    if (import_warrior_classes() != 0) {
        Py_DECREF(m);
        return NULL;
    }

    return m;
}
