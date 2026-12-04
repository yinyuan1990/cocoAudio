import { defineConfig } from 'vite'
import vue from '@vitejs/plugin-vue'
import path from 'path'

// 联调服务器：本地 dev 时把 /api 与 /admin(ws) 代理到心声服务器
const TARGET = 'http://47.112.149.119:40000'

export default defineConfig({
  plugins: [vue()],
  resolve: { alias: { '@': path.resolve(__dirname, 'src') } },
  server: {
    port: 3000,
    host: true,
    proxy: {
      '/api': { target: TARGET, changeOrigin: true },
      '/app': { target: TARGET, changeOrigin: true },   // App 更新的公开接口 / APK 下载（后台"预览接口返回"用）
      '/admin': { target: TARGET.replace('http', 'ws'), ws: true, changeOrigin: true }
    }
  }
})
