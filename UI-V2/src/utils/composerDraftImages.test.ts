// @vitest-environment jsdom
import { afterEach, describe, expect, it } from 'vitest'
import { acknowledgeChatComposerDraft, beginStagingAttachments, finishStagingAttachments, readChatComposerDraft, removeComposerDrafts, updateComposerAttachments, writeChatComposerDraft, type LocalAttachment } from './composerDraftStorage'

const image = (id: string) => ({ id, name: 'image.png', type: 'image', size: 1, path: `/staged/${id}.png` })
const chip = (id: string, status: LocalAttachment['status'] = 'ready') => ({ ...image(id), status })
const KEY = 'uam-chat-composer-draft-v1:chat'
afterEach(() => removeComposerDrafts(['chat']))

/** What is left once the app has closed: only what was saved. */
function restart() {
  const saved = localStorage.getItem(KEY)!
  removeComposerDrafts(['chat'])
  localStorage.setItem(KEY, saved)
  return readChatComposerDraft('chat')
}

describe('images in a saved draft', () => {
  it('drops the marker of an unfinished copy after a send of a same-named image was accepted', () => {
    const text = 'look [Image: image.png] newer [Image: image.png] '
    const submitted = { text: 'look [Image: image.png]', attachments: [image('sent')] }
    updateComposerAttachments('chat', () => [chip('sent'), chip('late', 'staging')])
    writeChatComposerDraft('chat', { text, attachments: [image('sent')], images: [{ id: 'sent', start: 5 }, { id: 'late', start: 30 }] })
    acknowledgeChatComposerDraft('chat', 0, submitted)
    expect(readChatComposerDraft('chat').text).toBe('look newer [Image: image.png] ')
    expect(restart()).toMatchObject({ text: 'look newer ', attachments: [] })
  })

  it('saves finished copies in the order of the saved text, whichever ends first', () => {
    beginStagingAttachments('chat', [chip('two', 'staging'), chip('one', 'staging')])
    writeChatComposerDraft('chat', { text: '[Image: image.png] [Image: image.png] ', attachments: [], images: [{ id: 'one', start: 0 }, { id: 'two', start: 19 }] })
    finishStagingAttachments('chat', [image('two')])
    finishStagingAttachments('chat', [image('one')])
    expect(restart().attachments.map((item) => item.id)).toEqual(['one', 'two'])
  })
})
