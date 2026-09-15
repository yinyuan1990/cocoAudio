import request from './request'

export const login = (data) => request.post('/login', data)
export const getStats = () => request.get('/stats')
export const getSessions = () => request.get('/sessions')
export const getSession = (id) => request.get('/session', { params: { id } })
export const getLogs = () => request.get('/logs')
export const setMode = (mode) => request.post('/mode', { mode })
export const sendCommand = (payload) => request.post('/command', payload)
export const kickDevice = (device_id) => request.post('/kick', { device_id })

// App 更新（版本号 / 强制更新 / APK 托管）
export const getAppUpdate = () => request.get('/app/update')
export const saveAppUpdate = (data) => request.post('/app/update', data)
export const clearAppUpdate = (platform) => request.post('/app/update', { platform, clear: true })
export const listApk = () => request.get('/app/apk/list')
export const deleteApk = (name) => request.post('/app/apk/delete', { name })
// 原始二进制上传（body 就是文件），大文件不设超时
export const uploadApk = (file, onProgress) => request.post('/app/apk', file, {
  params: { name: file.name },
  headers: { 'Content-Type': 'application/octet-stream' },
  timeout: 0,
  onUploadProgress: onProgress
})
