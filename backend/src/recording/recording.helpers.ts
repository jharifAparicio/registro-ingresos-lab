import { spawn, ChildProcessByStdio } from 'node:child_process'
import { Writable, Readable } from 'node:stream'
import { mkdirSync, statSync } from 'node:fs'
import { join, resolve } from 'node:path'

export type FfmpegChildProcess = ChildProcessByStdio<Writable, null, Readable>

export interface FfmpegCloseResult {
  code: number | null
  signal: NodeJS.Signals | null
}

export function buildRecordingOutputPath(eventId: string, now: Date = new Date()): string {
  const storageBase = resolve(process.env.STORAGE_PATH || '../storage')
  const dateFolder = now.toISOString().slice(0, 10)
  const dir = join(storageBase, dateFolder)

  mkdirSync(dir, { recursive: true })

  return join(dir, `${eventId}.mp4`)
}

export function spawnFfmpegRecording(streamUrl: string, outputPath: string): FfmpegChildProcess {
  return spawn(
    'ffmpeg',
    [
      '-hide_banner',
      '-loglevel',
      'warning',
      '-y',
      '-rw_timeout',
      '15000000',
      '-i',
      streamUrl,
      '-an',
      '-c:v',
      'libx264',
      '-preset',
      'ultrafast',
      '-pix_fmt',
      'yuv420p',
      '-movflags',
      '+faststart',
      outputPath
    ],
    {
      stdio: ['pipe', 'ignore', 'pipe']
    }
  )
}

export function readFileSizeSafe(filePath: string): number {
  try {
    return statSync(filePath).size
  } catch {
    return 0
  }
}