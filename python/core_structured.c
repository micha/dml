#define PY_SSIZE_T_CLEAN
#include "core_internal.h"
#include "dml/structured.h"
#include <math.h>
#include <string.h>

/* Host-value conversion only: preserve insertion order and numeric type. The
 * native service parses, validates, sorts and formats the canonical result. */
typedef struct {
  char *data;
  size_t len, capacity, maximum;
} host_json;

static int append(host_json *out, const char *data, size_t length) {
  if (length > out->maximum - out->len) {
    PyErr_SetString(PyExc_OverflowError, "structured input exceeds document limit");
    return 0;
  }
  size_t needed = out->len + length;
  if (needed > out->capacity) {
    size_t capacity = out->capacity ? out->capacity : 128;
    while (capacity < needed) {
      capacity = capacity > out->maximum / 2 ? out->maximum : capacity * 2;
    }
    char *next = PyMem_Realloc(out->data, capacity);
    if (next == NULL) { PyErr_NoMemory(); return 0; }
    out->data = next;
    out->capacity = capacity;
  }
  if (length) memcpy(out->data + out->len, data, length);
  out->len = needed;
  return 1;
}

static int string_token(host_json *out, PyObject *value) {
  Py_ssize_t length;
  const char *text = PyUnicode_AsUTF8AndSize(value, &length);
  if (text == NULL || !append(out, "\"", 1)) return 0;
  static const char hex[] = "0123456789abcdef";
  for (Py_ssize_t i = 0; i < length; ++i) {
    unsigned char byte = (unsigned char)text[i];
    if (byte == '"' || byte == '\\') {
      char escaped[2] = {'\\', (char)byte};
      if (!append(out, escaped, 2)) return 0;
    } else if (byte == '\b' || byte == '\t' || byte == '\n' || byte == '\f' || byte == '\r') {
      char escaped[2] = {'\\', byte == '\b' ? 'b' : byte == '\t' ? 't' :
                                    byte == '\n' ? 'n' : byte == '\f' ? 'f' : 'r'};
      if (!append(out, escaped, 2)) return 0;
    } else if (byte < 32) {
      char escaped[6] = {'\\', 'u', '0', '0', hex[byte >> 4], hex[byte & 15]};
      if (!append(out, escaped, 6)) return 0;
    } else if (!append(out, text + i, 1)) return 0;
  }
  return append(out, "\"", 1);
}

/* Decimal conversion in 9-digit chunks avoids CPython's configurable int-string
 * digit limit without changing process-global settings or using binary64. */
static int integer_token(host_json *out, PyObject *value) {
  PyObject *current = PyNumber_Absolute(value);
  PyObject *base = current == NULL ? NULL : PyLong_FromLong(1000000000L);
  PyObject *chunks = base == NULL ? NULL : PyList_New(0);
  if (chunks == NULL) { Py_XDECREF(current); Py_XDECREF(base); return 0; }
  int ok = 1;
  while (PyObject_IsTrue(current) == 1) {
    if ((size_t)PyList_GET_SIZE(chunks) > out->maximum / 9) {
      PyErr_SetString(PyExc_OverflowError, "structured integer exceeds document limit");
      ok = 0; break;
    }
    PyObject *pair = PyNumber_Divmod(current, base);
    if (pair == NULL) { ok = 0; break; }
    PyObject *quotient = PyTuple_GET_ITEM(pair, 0);
    Py_INCREF(quotient);
    ok = PyList_Append(chunks, PyTuple_GET_ITEM(pair, 1)) == 0;
    Py_DECREF(current);
    current = quotient;
    Py_DECREF(pair);
    if (!ok) break;
  }
  int negative = ok ? PyObject_RichCompareBool(value, Py_False, Py_LT) : 0;
  if (negative < 0) ok = 0;
  if (ok && negative) ok = append(out, "-", 1);
  Py_ssize_t count = PyList_GET_SIZE(chunks);
  if (ok && count == 0) ok = append(out, "0", 1);
  for (Py_ssize_t i = count; ok && i > 0; --i) {
    unsigned long number = PyLong_AsUnsignedLong(PyList_GET_ITEM(chunks, i - 1));
    if (number == (unsigned long)-1 && PyErr_Occurred()) { ok = 0; break; }
    char digits[9];
    for (int j = 8; j >= 0; --j) { digits[j] = '0' + number % 10; number /= 10; }
    size_t start = 0;
    if (i == count) while (start < 8 && digits[start] == '0') ++start;
    ok = append(out, digits + start, 9 - start);
  }
  Py_DECREF(current); Py_DECREF(base); Py_DECREF(chunks);
  return ok;
}

static int value_token(host_json *out, PyObject *value, unsigned depth) {
  if (value == Py_None) return append(out, "null", 4);
  if (PyBool_Check(value)) return append(out, value == Py_True ? "true" : "false", value == Py_True ? 4 : 5);
  if (PyLong_CheckExact(value)) return integer_token(out, value);
  if (PyFloat_CheckExact(value)) {
    if (!isfinite(PyFloat_AS_DOUBLE(value))) {
      PyErr_SetString(PyExc_ValueError, "non-finite structured number"); return 0;
    }
    PyObject *text = PyObject_Repr(value);
    if (text == NULL) return 0;
    Py_ssize_t length;
    const char *token = PyUnicode_AsUTF8AndSize(text, &length);
    int ok = token != NULL && append(out, token, (size_t)length);
    Py_DECREF(text);
    return ok;
  }
  if (PyUnicode_Check(value)) return string_token(out, value);
  if (PyDict_CheckExact(value) || PyList_CheckExact(value) || PyTuple_CheckExact(value)) {
    if (depth >= DML_STRUCTURED_MAX_DEPTH) {
      PyErr_SetString(PyExc_ValueError, "structured nesting exceeds 64 containers"); return 0;
    }
    int object = PyDict_CheckExact(value);
    if (!append(out, object ? "{" : "[", 1)) return 0;
    if (object) {
      Py_ssize_t position = 0;
      PyObject *key, *item;
      int first = 1;
      while (PyDict_Next(value, &position, &key, &item)) {
        if (!PyUnicode_Check(key)) {
          PyErr_SetString(PyExc_TypeError, "structured object keys must be strings"); return 0;
        }
        if ((!first && !append(out, ",", 1)) || !string_token(out, key) ||
            !append(out, ":", 1) || !value_token(out, item, depth + 1)) return 0;
        first = 0;
      }
    } else {
      Py_ssize_t count = PySequence_Size(value);
      for (Py_ssize_t i = 0; i < count; ++i) {
        PyObject *item = PyList_CheckExact(value) ? PyList_GET_ITEM(value, i) : PyTuple_GET_ITEM(value, i);
        if ((i && !append(out, ",", 1)) || !value_token(out, item, depth + 1)) return 0;
      }
    }
    return append(out, object ? "}" : "]", 1);
  }
  PyErr_SetString(PyExc_TypeError, "expected JSON null, bool, int, float, string, list, tuple or dict");
  return 0;
}

static PyObject *copy_output(PyObject *self, dml_service_code code,
    dml_service_error *error, dml_buffer *out) {
  if (code != DML_SERVICE_OK) return dml_python_raise_service(self, code, error);
  PyObject *result = PyBytes_FromStringAndSize((const char *)out->data, (Py_ssize_t)out->len);
  dml_buffer_free(out);
  return result;
}

static int maximum_valid(PyObject *value, size_t *out) {
  if (value == NULL) { *out = DML_STRUCTURED_MAX_SIZE; return 1; }
  if (!PyLong_CheckExact(value)) {
    PyErr_SetString(PyExc_TypeError, "structured maximum must be an exact int"); return 0;
  }
  Py_ssize_t maximum = PyLong_AsSsize_t(value);
  if (maximum == -1 && PyErr_Occurred()) return 0;
  if (maximum <= 0 || (size_t)maximum > DML_STRUCTURED_MAX_SIZE) {
    PyErr_SetString(PyExc_ValueError, "structured maximum outside native bounds"); return 0;
  }
  *out = (size_t)maximum;
  return 1;
}

static PyObject *structured_canonicalize(PyObject *self, PyObject *args) {
  PyObject *input, *strict = Py_False, *maximum_obj = NULL;
  size_t maximum;
  if (!PyArg_ParseTuple(args, "O|OO:structured_canonicalize", &input, &strict, &maximum_obj)) return NULL;
  dml_bytes bytes;
  if (!dml_python_read_bytes(input, &bytes) || !maximum_valid(maximum_obj, &maximum)) return NULL;
  if (!PyBool_Check(strict)) { PyErr_SetString(PyExc_TypeError, "require_canonical must be bool"); return NULL; }
  dml_structured_options options = {(size_t)maximum, (size_t)maximum, strict == Py_True};
  dml_buffer out = {0}; dml_service_error error = {0};
  dml_service_code code = dml_structured_canonicalize(bytes, &options, &out, &error);
  return copy_output(self, code, &error, &out);
}

static PyObject *structured_encode(PyObject *self, PyObject *args) {
  PyObject *value, *maximum_obj = NULL;
  size_t maximum;
  if (!PyArg_ParseTuple(args, "O|O:structured_encode", &value, &maximum_obj) || !maximum_valid(maximum_obj, &maximum)) return NULL;
  host_json input = {.maximum = (size_t)maximum};
  if (!value_token(&input, value, 0)) { PyMem_Free(input.data); return NULL; }
  dml_structured_options options = {(size_t)maximum, (size_t)maximum, false};
  dml_buffer out = {0}; dml_service_error error = {0};
  dml_bytes bytes = {(const uint8_t *)input.data, input.len};
  dml_service_code code = dml_structured_canonicalize(bytes, &options, &out, &error);
  PyMem_Free(input.data);
  return copy_output(self, code, &error, &out);
}

static PyObject *structured_target(PyObject *self, PyObject *args) {
  PyObject *backend, *input, *strict = Py_False;
  if (!PyArg_ParseTuple(args, "OO|O:structured_target", &backend, &input, &strict)) return NULL;
  dml_bytes backend_bytes, input_bytes;
  if (!dml_python_read_bytes(backend, &backend_bytes) || !dml_python_read_bytes(input, &input_bytes)) return NULL;
  if (!PyBool_Check(strict)) { PyErr_SetString(PyExc_TypeError, "require_canonical must be bool"); return NULL; }
  dml_buffer out = {0}; dml_service_error error = {0};
  dml_service_code code = dml_structured_target(backend_bytes, input_bytes, strict == Py_True, &out, &error);
  return copy_output(self, code, &error, &out);
}

int dml_python_register_structured(PyObject *module) {
  static PyMethodDef methods[] = {
    {"structured_canonicalize", structured_canonicalize, METH_VARARGS, NULL},
    {"structured_encode", structured_encode, METH_VARARGS, NULL},
    {"structured_target", structured_target, METH_VARARGS, NULL},
    {NULL, NULL, 0, NULL}
  };
  return PyModule_AddFunctions(module, methods) < 0 ||
      PyModule_AddIntConstant(module, "STRUCTURED_MAX_SIZE", DML_STRUCTURED_MAX_SIZE) < 0 ||
      PyModule_AddIntConstant(module, "STRUCTURED_MAX_DEPTH", DML_STRUCTURED_MAX_DEPTH) < 0 ? -1 : 0;
}
