module.exports = {
  setTimeout(ms, value, options) {
    const signal = options && options.signal;
    return new Promise((resolve, reject) => {
      if (signal && signal.aborted) {
        reject(Object.assign(new Error('The operation was aborted'), { name: 'AbortError', code: 'ABORT_ERR' }));
        return;
      }
      const onAbort = () => {
        clearTimeout(id);
        reject(Object.assign(new Error('The operation was aborted'), { name: 'AbortError', code: 'ABORT_ERR' }));
      };
      const id = setTimeout(() => {
        if (signal) signal.removeEventListener('abort', onAbort);
        resolve(value);
      }, Math.max(0, Number(ms) || 0));
      if (signal) signal.addEventListener('abort', onAbort, { once: true });
    });
  },
};
